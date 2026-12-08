/*
 * If not stated otherwise in this file or this component's LICENSE file the
 * following copyright and licenses apply:
 *
 * Copyright 2026 RDK Management
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <websocket/JSONRPCLink.h>
#include <core/JSON.h>

#include <nopoll.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
bool DebugLoggingEnabled()
{
    static const bool enabled = []() {
        const char* value = std::getenv("SOFTMIC_DEBUG");
        return value != nullptr &&
               (std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0);
    }();
    return enabled;
}
}    // namespace

#define log_debug(...) do { if (DebugLoggingEnabled()) { std::cout << __VA_ARGS__ << std::endl; } } while (false)
#define log_info(...) std::cout << __VA_ARGS__ << std::endl
#define log_error(...) std::cerr << __VA_ARGS__ << std::endl

namespace {

constexpr size_t kMaxQueuedAudioBytes = 256 * 1024;
constexpr uint32_t kLifecycleSubscribeTimeoutMs = 5000;
constexpr char kLifecycleCallsign[] = "org.rdk.LifecycleManager.1";
volatile std::sig_atomic_t g_running = 1;

struct AppConfig {
    AppConfig(std::string id, std::string ipv6_address, std::string ipv4_address, uint16_t port)
              : app_id(std::move(id)), outward_address(std::move(ipv6_address)),
                outward_address_v4(std::move(ipv4_address)), outward_port(port) {}

    std::string app_id;
    std::string outward_address;
    std::string outward_address_v4;
    uint16_t outward_port = 0;
};

struct DaemonConfig {
    uint16_t inward_port = 0;
    std::string certificate;
    std::string private_key;
    std::vector<AppConfig> apps;
};

struct AudioFrame {
    std::vector<uint8_t> bytes;
};

struct SharedState {
    std::mutex mutex;
    std::string active_app_id;
    std::string active_instance_id;
    bool upstream_connected = false;
    uint64_t epoch = 0;
    std::vector<class AppEndpoint*> apps;
};

struct AppEndpoint {
    explicit AppEndpoint(AppConfig value, SharedState* shared_state)
                        : config(std::move(value)), shared(shared_state)
    {
        log_debug("AppEndpoint created for app " << config.app_id);
    }

    AppConfig config;
    SharedState* shared;
    noPollCtx* context = nullptr;
    std::vector<noPollConn*> listeners;
    noPollConn* client = nullptr;
    bool client_pending = false;
    std::mutex mutex;
    std::deque<AudioFrame> queue;
    size_t queued_bytes = 0;
    bool sync_pending = true;
};

struct IngressEndpoint {
    explicit IngressEndpoint(SharedState* shared_state) : shared(shared_state)
    {
        log_debug("IngressEndpoint created");
    }

    SharedState* shared;
    noPollCtx* context = nullptr;
    std::vector<noPollConn*> listeners;
};

bool IsConfiguredApp(const SharedState& state, const std::string& app_id)
{
    return std::any_of(state.apps.begin(), state.apps.end(),
                        [&app_id](const AppEndpoint* app) {
                            log_debug("Checking configured app " << app->config.app_id << " against " << app_id);
                            return app->config.app_id == app_id;
                        });
}

void MarkSyncPending(SharedState& state)
{
    for (AppEndpoint* app : state.apps) {
        std::lock_guard<std::mutex> lock(app->mutex);
        app->sync_pending = true;
        app->queue.clear();
        app->queued_bytes = 0;
    }
}

void PublishAudio(SharedState& state, const uint8_t* bytes, size_t size)
{
    std::lock_guard<std::mutex> state_lock(state.mutex);
    if (!state.upstream_connected) {
        log_debug("Dropping audio: upstream is not connected");
        return;
    }

    for (AppEndpoint* app : state.apps) {
        if (app->config.app_id != state.active_app_id) {
            log_debug("Skipping audio for inactive app " << app->config.app_id);
            continue;
        }
        std::lock_guard<std::mutex> lock(app->mutex);
        if (app->client == nullptr) {
            continue;
        }
        while (!app->queue.empty() && app->queued_bytes + size > kMaxQueuedAudioBytes) {
            app->queued_bytes -= app->queue.front().bytes.size();
            app->queue.pop_front();
        }
        if (size <= kMaxQueuedAudioBytes) {
            AudioFrame frame;
            frame.bytes.assign(bytes, bytes + size);
            app->queued_bytes += size;
            app->queue.push_back(std::move(frame));
        }
    }
}

void SetUpstreamConnected(SharedState& state, bool connected)
{
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.upstream_connected == connected) {
            return;
        }
        state.upstream_connected = connected;
        ++state.epoch;
    }
    MarkSyncPending(state);
    log_debug("Upstream connection state changed to " << (connected ? "connected" : "disconnected"));
}

void SetLifecycleState(SharedState& state, const std::string& app_id, const std::string& instance_id, const std::string& new_state)
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (new_state == "ACTIVE") {
            const std::string next_app_id = IsConfiguredApp(state, app_id) ? app_id : "";
            const std::string next_instance_id = next_app_id.empty() ? "" : instance_id;
            changed = state.active_app_id != next_app_id ||
                                state.active_instance_id != next_instance_id;
            state.active_app_id = next_app_id;
            state.active_instance_id = next_instance_id;
        } else if (state.active_app_id == app_id && (instance_id.empty() || state.active_instance_id == instance_id)) {
            changed = true;
            state.active_app_id.clear();
            state.active_instance_id.clear();
        }
        if (changed) {
            log_debug("Lifecycle state changed for app " << app_id << " to " << new_state);
            ++state.epoch;
        }
    }
    if (changed) {
        MarkSyncPending(state);
    }
}

struct LifecycleNotification : public WPEFramework::Core::JSON::Container {
    LifecycleNotification() {
        Add(_T("appId"), &app_id);
        Add(_T("appInstanceId"), &app_instance_id);
        Add(_T("newLifecycleState"), &new_state);
    }

    WPEFramework::Core::JSON::String app_id;
    WPEFramework::Core::JSON::String app_instance_id;
    WPEFramework::Core::JSON::String new_state;
};

struct InwardConfigJson : public WPEFramework::Core::JSON::Container {
    InwardConfigJson() {
        Add(_T("port"), &port);
        Add(_T("certificate"), &certificate);
        Add(_T("privateKey"), &private_key);
    }

    WPEFramework::Core::JSON::DecUInt16 port;
    WPEFramework::Core::JSON::String certificate;
    WPEFramework::Core::JSON::String private_key;
};

struct AppConfigJson : public WPEFramework::Core::JSON::Container {
    AppConfigJson() {
        Init();
    }

    AppConfigJson(const AppConfigJson& other)
            : WPEFramework::Core::JSON::Container(),
                app_id(other.app_id),
                outward_address(other.outward_address),
                outward_address_v4(other.outward_address_v4),
                outward_port(other.outward_port) {
        Init();
    }

    AppConfigJson& operator=(const AppConfigJson& other) {
        app_id = other.app_id;
        outward_address = other.outward_address;
        outward_address_v4 = other.outward_address_v4;
        outward_port = other.outward_port;
        return *this;
    }

    WPEFramework::Core::JSON::String app_id;
    WPEFramework::Core::JSON::String outward_address;
    WPEFramework::Core::JSON::String outward_address_v4;
    WPEFramework::Core::JSON::DecUInt16 outward_port;

 private:
    void Init() {
        if (std::getenv("THUNDER_ACCESS") == nullptr) {
            log_error("THUNDER_ACCESS environment variable is not set(e.g: THUNDER_ACCESS=127.0.0.1:9998).");
        }
        Add(_T("appId"), &app_id);
        Add(_T("outwardAddress"), &outward_address);
        Add(_T("outwardAddressV4"), &outward_address_v4);
        Add(_T("outwardPort"), &outward_port);
        log_debug("AppConfigJson initialized for app " << app_id.Value() << " at " << outward_address.Value() << ":" << outward_port.Value());
    }
};

struct DaemonConfigJson : public WPEFramework::Core::JSON::Container {
    DaemonConfigJson() {
        Add(_T("inward"), &inward);
        Add(_T("apps"), &apps);
        log_debug("DaemonConfigJson initialized");
    }

    InwardConfigJson inward;
    WPEFramework::Core::JSON::ArrayType<AppConfigJson> apps;
};

struct SyncRequestJson : public WPEFramework::Core::JSON::Container {
    SyncRequestJson() {
        Add(_T("type"), &type);
        Add(_T("version"), &version);
        log_debug("SyncRequestJson initialized");
    }

    WPEFramework::Core::JSON::String type;
    WPEFramework::Core::JSON::DecUInt32 version;
};

struct SyncMessageJson : public WPEFramework::Core::JSON::Container {
    SyncMessageJson() {
        Add(_T("type"), &type);
        Add(_T("version"), &version);
        Add(_T("appId"), &app_id);
        Add(_T("active"), &active);
        Add(_T("streaming"), &streaming);
        Add(_T("epoch"), &epoch);
        log_debug("SyncMessageJson initialized");
    }

    WPEFramework::Core::JSON::String type;
    WPEFramework::Core::JSON::DecUInt32 version;
    WPEFramework::Core::JSON::String app_id;
    WPEFramework::Core::JSON::Boolean active;
    WPEFramework::Core::JSON::Boolean streaming;
    WPEFramework::Core::JSON::DecUInt64 epoch;
};

class LifecycleWatcher {
 public:
    explicit LifecycleWatcher(SharedState& state)
            : state_(state), link_(kLifecycleCallsign, nullptr, false, std::string()) {}

    bool Start() {
        using NotificationMethod = void (LifecycleWatcher::*)(const LifecycleNotification&);
        const NotificationMethod method = &LifecycleWatcher::OnLifecycleChanged;
        const uint32_t result = link_.Subscribe<LifecycleNotification>(
                kLifecycleSubscribeTimeoutMs, "onAppLifecycleStateChanged", method, this);

        if (result != WPEFramework::Core::ERROR_NONE &&
                result != WPEFramework::Core::ERROR_DUPLICATE_KEY) {
            std::cerr << "LifecycleManager subscription failed: " << result << '\n';
            return false;
        }
        return true;
    }

 private:
    void OnLifecycleChanged(const LifecycleNotification& notification) {
        log_info("Lifecycle state changed for app " << notification.app_id.Value() << " to " << notification.new_state.Value());
        SetLifecycleState(state_, notification.app_id.Value(), notification.app_instance_id.Value(), notification.new_state.Value());
    }

    SharedState& state_;
    WPEFramework::JSONRPC::LinkType<WPEFramework::Core::JSON::IElement> link_;
};

void SendSync(AppEndpoint& app)
{
    noPollConn* client = nullptr;
    bool is_active = false;
    bool is_streaming = false;
    uint64_t epoch = 0;
    std::string active_app_id;
    {
        std::lock_guard<std::mutex> lock(app.shared->mutex);
        active_app_id = app.shared->active_app_id;
        is_active = active_app_id == app.config.app_id;
        is_streaming = is_active && app.shared->upstream_connected;
        epoch = app.shared->epoch;
    }
    {
        std::lock_guard<std::mutex> lock(app.mutex);
        client = app.client;
    }
    if (client == nullptr) {
        log_debug("Skipping SYNC for app " << app.config.app_id << ": no client connection");
        return;
    }

    SyncMessageJson message;
    message.type = "SYNC";
    message.version = 1;
    message.app_id = app.config.app_id;
    message.active = is_active;
    message.streaming = is_streaming;
    message.epoch = epoch;
    std::string serialized;
    if (message.ToString(serialized)) {
        const int sent = nopoll_conn_send_text(client, serialized.c_str(), static_cast<long>(serialized.size()));
        bool state_unchanged = false;
        {
            std::lock_guard<std::mutex> lock(app.shared->mutex);
            state_unchanged = app.shared->epoch == epoch;
        }
        std::lock_guard<std::mutex> lock(app.mutex);
        app.sync_pending = sent != static_cast<int>(serialized.size()) || !state_unchanged;
    }
    log_debug("Sent SYNC for app " << app.config.app_id << ": active=" << is_active << ", streaming=" << is_streaming << ", epoch=" << epoch);
}

void FlushAppQueue(AppEndpoint& app)
{
    bool send_sync = false;
    {
        std::lock_guard<std::mutex> lock(app.mutex);
        send_sync = app.sync_pending && app.client != nullptr;
    }
    if (send_sync) {
        SendSync(app);
        std::lock_guard<std::mutex> lock(app.mutex);
        if (app.sync_pending) {
            log_debug("Skipping queued audio for app " << app.config.app_id << ": SYNC is still pending");
            return;
        }
    }

    for (;;) {
        AudioFrame frame;
        noPollConn* client = nullptr;
        {
            std::lock_guard<std::mutex> lock(app.mutex);
            if (app.client == nullptr || app.queue.empty()) {
                log_debug("Skipping queued audio for app " << app.config.app_id << ": no client connection or queue is empty");
                return;
            }
            client = app.client;
            frame = std::move(app.queue.front());
            app.queued_bytes -= frame.bytes.size();
            app.queue.pop_front();
        }

        int sent = 0;
        {
            std::lock_guard<std::mutex> lock(app.shared->mutex);
            if (app.shared->active_app_id != app.config.app_id ||
                    !app.shared->upstream_connected) {
                log_debug("Skipping queued audio for app " << app.config.app_id << ": app is not active or upstream is disconnected");
                continue;
            }
            sent = nopoll_conn_send_binary(client, reinterpret_cast<const char*>(frame.bytes.data()),
                                           static_cast<long>(frame.bytes.size()));
        }
        if (sent != static_cast<int>(frame.bytes.size())) {
            std::lock_guard<std::mutex> lock(app.mutex);
            app.sync_pending = true;
            log_debug("Failed to send queued audio for app " << app.config.app_id << ": sent " << sent << " of " << frame.bytes.size() << " bytes");
            return;
        }
    }
}

nopoll_bool OnAppAccept(noPollCtx*, noPollConn* connection, noPollPtr user_data)
{
    auto* app = static_cast<AppEndpoint*>(user_data);
    {
        std::lock_guard<std::mutex> lock(app->mutex);
        if (app->client != nullptr || app->client_pending) {
            log_debug("Rejecting app connection for app " << app->config.app_id << ": client is already connected or pending");
            return nopoll_false;
        }
        app->client_pending = true;
    }
    nopoll_conn_set_on_close(connection, [](noPollCtx*, noPollConn* conn, noPollPtr data) {
        auto* endpoint = static_cast<AppEndpoint*>(data);
        std::lock_guard<std::mutex> lock(endpoint->mutex);
        if (endpoint->client == conn) {
            endpoint->client = nullptr;
            endpoint->queue.clear();
            endpoint->queued_bytes = 0;
        }
        endpoint->client_pending = false;
        log_debug("App connection closed for app " << endpoint->config.app_id);
    }, user_data);
    return nopoll_true;
}

nopoll_bool OnIngressAccept(noPollCtx*, noPollConn*, noPollPtr)
{
    log_debug("Ingress connection accepted");
    return nopoll_true;
}

nopoll_bool OnAppReady(noPollCtx*, noPollConn* connection, noPollPtr user_data)
{
    auto* app = static_cast<AppEndpoint*>(user_data);
    {
        std::lock_guard<std::mutex> lock(app->mutex);
        app->client = connection;
        app->client_pending = false;
        app->sync_pending = true;
        app->queue.clear();
        app->queued_bytes = 0;
    }
    nopoll_conn_set_on_close(connection, [](noPollCtx*, noPollConn* conn, noPollPtr data) {
        auto* endpoint = static_cast<AppEndpoint*>(data);
        std::lock_guard<std::mutex> lock(endpoint->mutex);
        if (endpoint->client == conn) {
            endpoint->client = nullptr;
            endpoint->queue.clear();
            endpoint->queued_bytes = 0;
        }
        log_debug("App connection closed for app " << endpoint->config.app_id);
    }, user_data);
    SendSync(*app);
    return nopoll_true;
}

void OnAppMessage(noPollCtx*, noPollConn* connection, noPollMsg* message, noPollPtr user_data)
{
    auto* app = static_cast<AppEndpoint*>(user_data);
    if (nopoll_msg_opcode(message) != NOPOLL_TEXT_FRAME) {
        log_debug("Ignoring non-text message from app " << app->config.app_id);
        return;
    }
    const char* payload = reinterpret_cast<const char*>(nopoll_msg_get_payload(message));
    const int payload_size = nopoll_msg_get_payload_size(message);
    if (payload == nullptr || payload_size <= 0) {
        log_debug("Ignoring empty message from app " << app->config.app_id);
        return;
    }
    SyncRequestJson request;
    if (request.FromString(std::string(payload, static_cast<size_t>(payload_size))) &&
            request.type.Value() == "SYNC_REQ") {
        log_debug("Received SYNC_REQ from app " << app->config.app_id);
        SendSync(*app);
    }
    (void)connection;
}

void OnIngressMessage(noPollCtx*, noPollConn*, noPollMsg* message, noPollPtr user_data)
{
    auto* ingress = static_cast<IngressEndpoint*>(user_data);
    if (nopoll_msg_opcode(message) != NOPOLL_BINARY_FRAME) {
        log_debug("Ignoring non-binary message from ingress");
        return;
    }
    const auto* payload = reinterpret_cast<const uint8_t*>(nopoll_msg_get_payload(message));
    const int payload_size = nopoll_msg_get_payload_size(message);
    if (payload_size > 0) {
        PublishAudio(*ingress->shared, payload, static_cast<size_t>(payload_size));
    } else {
        log_debug("Ignoring empty message from ingress");
    }
}

nopoll_bool OnIngressReady(noPollCtx*, noPollConn* connection, noPollPtr user_data)
{
    auto* ingress = static_cast<IngressEndpoint*>(user_data);
    SetUpstreamConnected(*ingress->shared, true);
    nopoll_conn_set_on_close(connection, [](noPollCtx*, noPollConn*, noPollPtr data) {
        auto* endpoint = static_cast<IngressEndpoint*>(data);
        SetUpstreamConnected(*endpoint->shared, false);
        log_debug("Ingress connection closed");
    }, user_data);
    return nopoll_true;
}

bool LoadConfig(const std::string& path, DaemonConfig* config)
{
    std::ifstream input(path);
    if (!input) {
        log_error("Cannot open config " << path << '\n');
        return false;
    }
    const std::string serialized((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    DaemonConfigJson parsed;
    if (!parsed.FromString(serialized) || !parsed.inward.port.IsSet() ||
            !parsed.inward.certificate.IsSet() || !parsed.inward.private_key.IsSet() ||
            !parsed.apps.IsSet() || parsed.apps.Length() == 0) {
        log_error("Invalid daemon config: malformed JSON or missing required fields\n");
        return false;
    }

    config->inward_port = parsed.inward.port.Value();
    config->certificate = parsed.inward.certificate.Value();
    config->private_key = parsed.inward.private_key.Value();
    if (config->inward_port == 0 || config->certificate.empty() ||
            config->private_key.empty()) {
        log_error("Invalid daemon config: inward port and TLS paths are required\n");
        return false;
    }

    auto app_iterator = parsed.apps.Elements();
    while (app_iterator.Next()) {
        const AppConfigJson& item = app_iterator.Current();
        if (!item.app_id.IsSet() || !item.outward_address.IsSet() ||
                !item.outward_address_v4.IsSet() ||
                !item.outward_port.IsSet() || item.app_id.Value().empty() ||
                item.outward_address.Value().empty() || item.outward_address_v4.Value().empty() ||
                item.outward_port.Value() == 0 ||
                item.outward_port.Value() == config->inward_port) {
            log_error("Invalid daemon config: each app needs appId, outwardAddress, outwardAddressV4, and a distinct port\n");
            return false;
        }
        const std::string app_id = item.app_id.Value();
        const uint16_t outward_port = item.outward_port.Value();
        const bool duplicate = std::any_of(
                config->apps.begin(), config->apps.end(),
                [&app_id, outward_port](const AppConfig& existing) {
                    return existing.app_id == app_id || existing.outward_port == outward_port;
                });
        if (duplicate) {
            log_error("Invalid daemon config: duplicate appId or outwardPort\n");
            return false;
        }
        config->apps.emplace_back(app_id, item.outward_address.Value(),
                      item.outward_address_v4.Value(), outward_port);
    }
    return true;
}

bool StartAppEndpoint(AppEndpoint& app)
{
    app.context = nopoll_ctx_new();
    if (app.context == nullptr) {
        return false;
    }
    nopoll_ctx_set_on_accept(app.context, OnAppAccept, &app);
    nopoll_ctx_set_on_ready(app.context, OnAppReady, &app);
    nopoll_ctx_set_on_msg(app.context, OnAppMessage, &app);
    const std::string port = std::to_string(app.config.outward_port);
    noPollConn* ipv6_listener = nopoll_listener_new_opts6(
        app.context, nullptr, app.config.outward_address.c_str(), port.c_str());
    if (ipv6_listener == nullptr || !nopoll_conn_is_ok(ipv6_listener)) {
        log_error("Failed to listen for app " << app.config.app_id << " on IPv6 address "
                  << app.config.outward_address << ':' << port << '\n');
        return false;
    }
    app.listeners.push_back(ipv6_listener);

    noPollConn* ipv4_listener = nopoll_listener_new_opts(
        app.context, nullptr, app.config.outward_address_v4.c_str(), port.c_str());
    if (ipv4_listener == nullptr || !nopoll_conn_is_ok(ipv4_listener)) {
        log_error("Failed to listen for app " << app.config.app_id << " on IPv4 address "
                  << app.config.outward_address_v4 << ':' << port << '\n');
        return false;
    }
    app.listeners.push_back(ipv4_listener);
    log_info("Listening for app " << app.config.app_id << " on ["
             << app.config.outward_address << "]:" << port << " and "
             << app.config.outward_address_v4 << ':' << port << '\n');
    return true;
}

bool StartIngress(IngressEndpoint& ingress, const DaemonConfig& config)
{
    ingress.context = nopoll_ctx_new();
    if (ingress.context == nullptr) {
        log_error("Failed to create ingress context\n");
        return false;
    }
    noPollConnOpts* options = nopoll_conn_opts_new();
    if (options == nullptr) {
        log_error("Failed to create ingress connection options\n");
        return false;
    }
    std::ifstream certificate_file(config.certificate, std::ios::binary);
    if (!certificate_file) {
        log_error("Cannot read ingress certificate " << config.certificate << '\n');
        nopoll_conn_opts_free(options);
        return false;
    }
    std::ifstream private_key_file(config.private_key, std::ios::binary);
    if (!private_key_file) {
        log_error("Cannot read ingress private key " << config.private_key << '\n');
        nopoll_conn_opts_free(options);
        return false;
    }
    nopoll_conn_opts_set_ssl_protocol(options, NOPOLL_METHOD_TLSV1_2);
    nopoll_conn_opts_ssl_host_verify(options, nopoll_false);
    if (!nopoll_conn_opts_set_ssl_certs(options, config.certificate.c_str(), config.private_key.c_str(), nullptr, nullptr)) {
        log_error("Failed to load ingress TLS certificate/key: certificate=" << config.certificate
                  << ", privateKey=" << config.private_key << '\n');
        nopoll_conn_opts_free(options);
        return false;
    }
    nopoll_ctx_set_on_accept(ingress.context, OnIngressAccept, &ingress);
    nopoll_ctx_set_on_ready(ingress.context, OnIngressReady, &ingress);
    nopoll_ctx_set_on_msg(ingress.context, OnIngressMessage, &ingress);
    const std::string port = std::to_string(config.inward_port);
    errno = 0;
    noPollConn* ipv6_listener = nopoll_listener_tls_new_opts6(
            ingress.context, options, "::1", port.c_str());
    if (ipv6_listener == nullptr || !nopoll_conn_is_ok(ipv6_listener)) {
        const int listen_error = errno;
        log_error("Failed to listen for controlMgr WSS on [::1]:" << port
                  << "; errno=" << listen_error << " (" << std::strerror(listen_error) << ")\n");
        nopoll_conn_opts_free(options);
        return false;
    }
    ingress.listeners.push_back(ipv6_listener);

    errno = 0;
    noPollConn* ipv4_listener = nopoll_listener_tls_new_opts(
            ingress.context, options, "127.0.0.1", port.c_str());
    if (ipv4_listener == nullptr || !nopoll_conn_is_ok(ipv4_listener)) {
        const int listen_error = errno;
        log_error("Failed to listen for controlMgr WSS on 127.0.0.1:" << port
                  << "; errno=" << listen_error << " (" << std::strerror(listen_error) << ")\n");
        nopoll_conn_opts_free(options);
        return false;
    }
    ingress.listeners.push_back(ipv4_listener);
    nopoll_conn_opts_free(options);

    log_info("Listening for controlMgr WSS on [::1]:" << port
             << " and 127.0.0.1:" << port << '\n');
    return true;
}

void StopEndpoint(AppEndpoint& app)
{
    if (app.context != nullptr) {
        nopoll_ctx_unref(app.context);
        app.context = nullptr;
        log_info("Stopped app " << app.config.app_id << '\n');
    }
}

void StopIngress(IngressEndpoint& ingress)
{
    if (ingress.context != nullptr) {
        nopoll_ctx_unref(ingress.context);
        ingress.context = nullptr;
        log_info("Stopped ingress\n");
    }
}

void SignalHandler(int)
{
    g_running = 0;
}

}    // namespace

typedef enum ErrorCode_t {
    ERROR_NONE = 0,
    ERROR_CONFIG = 2,
    ERROR_INGRESS = 3,
    ERROR_APP = 4,
    ERROR_LIFECYCLE = 5
} ErrorCode_t;

int main(int argc, char** argv)
{
    log_info("softmic-daemon v" << PROJECT_VERSION);
    const std::string config_path = argc > 1 ? argv[1] : "/etc/softmic/softmic.json";
    DaemonConfig config;
    if (!LoadConfig(config_path, &config)) {
        log_error("Failed to load configuration from " << config_path);
        return ERROR_CONFIG;
    }

    SharedState shared;
    std::vector<std::unique_ptr<AppEndpoint>> apps;
    for (const AppConfig& app_config : config.apps) {
        apps.emplace_back(new AppEndpoint(app_config, &shared));
        shared.apps.push_back(apps.back().get());
    }

    IngressEndpoint ingress(&shared);
    if (!StartIngress(ingress, config)) {
        log_error("Failed to start ingress endpoint");
        return ERROR_INGRESS;
    }
    for (auto& app : apps) {
        if (!StartAppEndpoint(*app)) {
            log_error("Failed to start app endpoint");
            StopIngress(ingress);
            for (auto& started : apps) {
                StopEndpoint(*started);
            }
            return ERROR_APP;
        }
    }

    LifecycleWatcher lifecycle(shared);
    if (!lifecycle.Start()) {
        log_error("Failed to start lifecycle watcher");
        StopIngress(ingress);
        for (auto& app : apps) {
            StopEndpoint(*app);
        }
        return ERROR_LIFECYCLE;
    }

    std::signal(SIGINT, SignalHandler);
    std::signal(SIGTERM, SignalHandler);
    while (g_running != 0) {
        nopoll_loop_wait(ingress.context, 10000);
        for (auto& app : apps) {
            nopoll_loop_wait(app->context, 0);
            FlushAppQueue(*app);
        }
    }

    log_info("Stopping softmic-daemon");
    StopIngress(ingress);
    for (auto& app : apps) {
        StopEndpoint(*app);
    }
    return ERROR_NONE;
}
