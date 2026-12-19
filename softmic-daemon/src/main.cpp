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
#include <libwebsockets.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <initializer_list>
#include <thread>
#include <utility>
#include <vector>

#ifndef PROJECT_VERSION
#define PROJECT_VERSION "0.0.1"
#endif

namespace {

bool DebugLoggingEnabled()
{
    static const bool enabled = []() {
        const char* value = std::getenv("SOFTMIC_DEBUG");
        return value != nullptr &&
               (std::string_view(value) == "1" || std::string_view(value) == "true");
    }();
    return enabled;
}

#define log_debug(...) do { if (DebugLoggingEnabled()) { std::cout << __VA_ARGS__ << std::endl; } } while (false)
#define log_info(...)  std::cout << __VA_ARGS__ << std::endl
#define log_error(...) std::cerr << __VA_ARGS__ << std::endl

constexpr size_t kMaxQueuedAudioBytes = 256 * 1024;
constexpr size_t kMaxSyncRequestBytes = 1024;
constexpr uint32_t kLifecycleSubscribeTimeoutMs = 5000;
constexpr int kSnapshotMaxRetries = 5;
constexpr auto kSnapshotRetryDelay = std::chrono::milliseconds(200);
constexpr char kLifecycleCallsign[] = "org.rdk.LifecycleManager.1";
constexpr char kAppManagerCallsign[] = "org.rdk.AppManager.1";

static_assert(std::atomic<std::sig_atomic_t>::is_always_lock_free, "The signal handler requires a lock-free stop flag");
std::atomic<std::sig_atomic_t> g_running{1};

struct AppConfig {
    std::string app_id;
    std::string outward_address;
    std::string outward_address_v4;
    uint16_t outward_port = 0;
};

struct DaemonConfig {
    uint16_t inward_port = 0;
    std::string certificate;
    std::string private_key;
    bool enforce_egress_peers = true;
    std::vector<AppConfig> apps;
};

struct AudioFrame {
    std::vector<uint8_t> bytes;
};

struct AppEndpoint;

struct SharedState {
    std::mutex mutex;
    lws_context* lws_ctx = nullptr;
    std::string active_app_id;
    std::string active_instance_id;
    bool upstream_connected = false;
    bool enforce_egress_peers = true;
    uint64_t epoch = 0;
    uint64_t lifecycle_events = 0;
    std::vector<AppEndpoint*> apps;
};

struct AppEndpoint {
    AppEndpoint(AppConfig cfg, SharedState* shared_state)
        : config(std::move(cfg)),
          shared(shared_state),
          vhost_name_v4("app-v4-" + config.app_id),
          vhost_name_v6("app-v6-" + config.app_id) {}

    AppConfig config;
    SharedState* shared;
    std::string vhost_name_v4;
    std::string vhost_name_v6;
    lws_vhost* vhost_v4 = nullptr;
    lws_vhost* vhost_v6 = nullptr;

    std::mutex mutex;
    lws* client = nullptr;
    std::string pending_instance_id;
    std::string client_instance_id;
    bool close_client = false;
    std::deque<AudioFrame> queue;
    size_t queued_bytes = 0;
    uint64_t audio_frames_sent = 0;
    uint64_t audio_bytes_sent = 0;
    uint64_t audio_frames_dropped = 0;
    uint64_t audio_bytes_dropped = 0;
    bool sync_pending = true;
    std::string sync_request_buffer;
};

struct IngressEndpoint {
    explicit IngressEndpoint(SharedState* shared_state) : shared(shared_state) {}

    SharedState* shared;
    lws_vhost* vhost = nullptr;
    std::mutex mutex;
    lws* active_client = nullptr;
    uint64_t audio_frames_received = 0;
    uint64_t audio_bytes_received = 0;
};

void WakeEventLoop(SharedState& state)
{
    lws_context* ctx = nullptr;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        ctx = state.lws_ctx;
    }
    if (ctx != nullptr) {
        lws_cancel_service(ctx);
    }
}

bool IsConfiguredApp(const SharedState& state, std::string_view app_id)
{
    return std::any_of(state.apps.begin(), state.apps.end(),
                       [app_id](const AppEndpoint* app) {
                           return app->config.app_id == app_id;
                       });
}

void MarkSyncPending(SharedState& state)
{
    for (AppEndpoint* app : state.apps) {
        std::lock_guard<std::mutex> app_lock(app->mutex);
        app->sync_pending = true;
        if (state.enforce_egress_peers &&
            app->client != nullptr &&
            (state.active_app_id != app->config.app_id ||
             app->client_instance_id != state.active_instance_id)) {
            app->close_client = true;
        }
        if (state.active_app_id != app->config.app_id) {
            app->queue.clear();
            app->queued_bytes = 0;
        }
    }
    if (state.lws_ctx != nullptr) {
        lws_cancel_service(state.lws_ctx);
    }
}

void PublishAudio(SharedState& state, const uint8_t* bytes, size_t size)
{
    bool wake = false;
    {
        std::lock_guard<std::mutex> state_lock(state.mutex);
        if (!state.upstream_connected) {
            return;
        }
        for (AppEndpoint* app : state.apps) {
            if (app->config.app_id != state.active_app_id) {
                continue;
            }
            std::lock_guard<std::mutex> app_lock(app->mutex);
            if (app->client == nullptr || app->close_client) {
                log_debug("Frame dropped: app " << app->config.app_id << " not connected");
                continue;
            }
            if (state.enforce_egress_peers &&
                (state.active_instance_id.empty() ||
                 app->client_instance_id != state.active_instance_id)) {
                log_debug("Frame dropped: app " << app->config.app_id << " instance mismatch");
                continue;
            }
            while (!app->queue.empty() && app->queued_bytes + size > kMaxQueuedAudioBytes) {
                const size_t dropped_size = app->queue.front().bytes.size();
                app->queued_bytes -= dropped_size;
                app->queue.pop_front();
                ++app->audio_frames_dropped;
                app->audio_bytes_dropped += dropped_size;
                log_debug("Frame dropped due to queue overflow for " << app->config.app_id);
            }
            if (size <= kMaxQueuedAudioBytes) {
                AudioFrame frame;
                frame.bytes.assign(bytes, bytes + size);
                app->queued_bytes += size;
                app->queue.push_back(std::move(frame));
                wake = true;
            }
        }
    }
    if (wake) {
        WakeEventLoop(state);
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
        MarkSyncPending(state);
    }
    log_debug("Upstream connection state changed to " << (connected ? "connected" : "disconnected"));
}

void ClearActiveRouteLocked(SharedState& state)
{
    const bool changed = !state.active_app_id.empty() || !state.active_instance_id.empty();
    state.active_app_id.clear();
    state.active_instance_id.clear();
    ++state.lifecycle_events;
    if (changed) {
        ++state.epoch;
        MarkSyncPending(state);
    }
}

bool ApplyLifecycleTransitionLocked(SharedState& state,
                                    const std::string& app_id,
                                    const std::string& instance_id,
                                    std::string_view new_state)
{
    bool changed = false;
    if (new_state == "ACTIVE" || new_state == "APP_STATE_ACTIVE") {
        const std::string next_app_id = IsConfiguredApp(state, app_id) ? app_id : "";
        const std::string next_instance_id = next_app_id.empty() ? "" : instance_id;
        changed = (state.active_app_id != next_app_id) ||
                  (state.active_instance_id != next_instance_id);
        state.active_app_id = next_app_id;
        state.active_instance_id = next_instance_id;
    } else if (state.active_app_id == app_id &&
               (instance_id.empty() || state.active_instance_id == instance_id)) {
        changed = true;
        state.active_app_id.clear();
        state.active_instance_id.clear();
    }
    if (changed) {
        ++state.epoch;
        MarkSyncPending(state);
    }
    return changed;
}

struct PluginStatusJson : public WPEFramework::Core::JSON::Container {
    PluginStatusJson() { Add(_T("state"), &state); }
    PluginStatusJson(const PluginStatusJson& other)
        : WPEFramework::Core::JSON::Container(), state(other.state) {
        Add(_T("state"), &state);
    }
    PluginStatusJson& operator=(const PluginStatusJson& other) {
        state = other.state;
        return *this;
    }
    WPEFramework::Core::JSON::String state;
};

struct CrunStatusJson : public WPEFramework::Core::JSON::Container {
    CrunStatusJson() {
        Add(_T("pid"), &pid);
        Add(_T("bundle"), &bundle);
    }
    WPEFramework::Core::JSON::DecUInt32 pid;
    WPEFramework::Core::JSON::String bundle;
};

struct OciConfigJson : public WPEFramework::Core::JSON::Container {
    OciConfigJson() { Add(_T("hostname"), &hostname); }
    WPEFramework::Core::JSON::String hostname;
};

struct LifecycleNotification : public WPEFramework::Core::JSON::Container {
    LifecycleNotification() { Init(); }
    LifecycleNotification(const LifecycleNotification& other)
        : WPEFramework::Core::JSON::Container(),
          app_id(other.app_id),
          app_instance_id(other.app_instance_id),
          new_state(other.new_state) { Init(); }
    LifecycleNotification& operator=(const LifecycleNotification& other) {
        app_id = other.app_id;
        app_instance_id = other.app_instance_id;
        new_state = other.new_state;
        return *this;
    }
    WPEFramework::Core::JSON::String app_id;
    WPEFramework::Core::JSON::String app_instance_id;
    WPEFramework::Core::JSON::String new_state;

 private:
    void Init() {
        Add(_T("appId"), &app_id);
        Add(_T("appInstanceId"), &app_instance_id);
        Add(_T("newLifecycleState"), &new_state);
    }
};

struct LoadedAppJson : public WPEFramework::Core::JSON::Container {
    LoadedAppJson() { Init(); }
    LoadedAppJson(const LoadedAppJson& other)
        : WPEFramework::Core::JSON::Container(),
          app_id(other.app_id),
          app_instance_id(other.app_instance_id),
          lifecycle_state(other.lifecycle_state) { Init(); }
    LoadedAppJson& operator=(const LoadedAppJson& other) {
        app_id = other.app_id;
        app_instance_id = other.app_instance_id;
        lifecycle_state = other.lifecycle_state;
        return *this;
    }
    WPEFramework::Core::JSON::String app_id;
    WPEFramework::Core::JSON::String app_instance_id;
    WPEFramework::Core::JSON::String lifecycle_state;

 private:
    void Init() {
        Add(_T("appId"), &app_id);
        Add(_T("appInstanceId"), &app_instance_id);
        Add(_T("lifecycleState"), &lifecycle_state);
    }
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
    AppConfigJson() { Init(); }
    AppConfigJson(const AppConfigJson& other)
        : WPEFramework::Core::JSON::Container(),
          app_id(other.app_id),
          outward_address(other.outward_address),
          outward_address_v4(other.outward_address_v4),
          outward_port(other.outward_port) { Init(); }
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
        Add(_T("appId"), &app_id);
        Add(_T("outwardAddress"), &outward_address);
        Add(_T("outwardAddressV4"), &outward_address_v4);
        Add(_T("outwardPort"), &outward_port);
    }
};

struct DaemonConfigJson : public WPEFramework::Core::JSON::Container {
    DaemonConfigJson() {
        Add(_T("inward"), &inward);
        Add(_T("enforceEgressPeers"), &enforce_egress_peers);
        Add(_T("apps"), &apps);
    }
    InwardConfigJson inward;
    WPEFramework::Core::JSON::Boolean enforce_egress_peers;
    WPEFramework::Core::JSON::ArrayType<AppConfigJson> apps;
};

struct SyncRequestJson : public WPEFramework::Core::JSON::Container {
    SyncRequestJson() {
        Add(_T("type"), &type);
        Add(_T("version"), &version);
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
    }
    WPEFramework::Core::JSON::String type;
    WPEFramework::Core::JSON::DecUInt32 version;
    WPEFramework::Core::JSON::String app_id;
    WPEFramework::Core::JSON::Boolean active;
    WPEFramework::Core::JSON::Boolean streaming;
    WPEFramework::Core::JSON::DecUInt64 epoch;
};

bool IsPluginActivated(std::string_view callsign)
{
    WPEFramework::JSONRPC::LinkType<WPEFramework::Core::JSON::IElement> controller(
            "Controller.1", nullptr, false, std::string());
    WPEFramework::Core::JSON::Container params;
    WPEFramework::Core::JSON::ArrayType<PluginStatusJson> response;
    const std::string method = "status@" + std::string(callsign);
    const uint32_t rc = controller.Invoke<WPEFramework::Core::JSON::Container,
                                          WPEFramework::Core::JSON::ArrayType<PluginStatusJson>>(
            1000, method, params, response);
    if (rc != WPEFramework::Core::ERROR_NONE || response.Length() == 0) {
        return false;
    }
    auto it = response.Elements();
    return it.Next() && it.Current().state.Value() == "activated";
}

class LifecycleWatcher {
 public:
    explicit LifecycleWatcher(SharedState& state)
        : state_(state), link_(kLifecycleCallsign, nullptr, false, std::string()) {}

    bool Start() {
        const uint32_t result = link_.Subscribe<LifecycleNotification>(
                kLifecycleSubscribeTimeoutMs, "onAppLifecycleStateChanged",
                &LifecycleWatcher::OnLifecycleChanged, this);
        if (result != WPEFramework::Core::ERROR_NONE &&
                result != WPEFramework::Core::ERROR_DUPLICATE_KEY) {
            log_error("LifecycleManager subscription failed: " << result);
            return false;
        }
        for (int attempt = 0; attempt < kSnapshotMaxRetries && g_running != 0; ++attempt) {
            if (SeedActiveAppSnapshot()) {
                return true;
            }
            std::this_thread::sleep_for(kSnapshotRetryDelay);
        }
        log_error("Failed to seed active app snapshot after " << kSnapshotMaxRetries << " attempts");
        return false;
    }

 private:
    bool SeedActiveAppSnapshot() {
        uint64_t start_events = 0;
        {
            std::lock_guard<std::mutex> lock(state_.mutex);
            start_events = state_.lifecycle_events;
        }

        WPEFramework::JSONRPC::LinkType<WPEFramework::Core::JSON::IElement> app_manager(
                kAppManagerCallsign, nullptr, false, std::string());
        WPEFramework::Core::JSON::Container params;
        WPEFramework::Core::JSON::ArrayType<LoadedAppJson> response;
        const uint32_t rc = app_manager.Invoke<WPEFramework::Core::JSON::Container,
                                               WPEFramework::Core::JSON::ArrayType<LoadedAppJson>>(
                kLifecycleSubscribeTimeoutMs, "getLoadedApps", params, response);
        if (rc != WPEFramework::Core::ERROR_NONE) {
            log_debug("AppManager.getLoadedApps snapshot failed: " << rc);
            return false;
        }

        std::string found_app_id;
        std::string found_instance_id;
        std::string found_state;
        auto it = response.Elements();
        while (it.Next()) {
            const LoadedAppJson& item = it.Current();
            const std::string& state = item.lifecycle_state.Value();
            if ((state == "APP_STATE_ACTIVE" || state == "ACTIVE") && !item.app_id.Value().empty()) {
                found_app_id = item.app_id.Value();
                found_instance_id = item.app_instance_id.Value();
                found_state = state;
                break;
            }
        }

        {
            std::lock_guard<std::mutex> lock(state_.mutex);
            if (state_.lifecycle_events != start_events) {
                log_debug("Discarding stale getLoadedApps snapshot; live lifecycle event arrived in flight");
                return false;
            }
            if (found_app_id.empty()) {
                ClearActiveRouteLocked(state_);
            } else {
                ApplyLifecycleTransitionLocked(state_, found_app_id, found_instance_id, found_state);
            }
        }

        if (!found_app_id.empty()) {
            log_info("Seeded active app from snapshot: " << found_app_id);
        }
        return true;
    }

    void OnLifecycleChanged(const LifecycleNotification& notification) {
        const std::string app_id = notification.app_id.Value();
        const std::string instance_id = notification.app_instance_id.Value();
        const std::string new_state = notification.new_state.Value();
        {
            std::lock_guard<std::mutex> lock(state_.mutex);
            ++state_.lifecycle_events;
            ApplyLifecycleTransitionLocked(state_, app_id, instance_id, new_state);
        }
        log_info("Lifecycle state changed for app " << app_id << " to " << new_state);
    }

    SharedState& state_;
    WPEFramework::JSONRPC::LinkType<WPEFramework::Core::JSON::IElement> link_;
};

bool IsValidIdToken(std::string_view token)
{
    if (token.empty() || token == "." || token == "..") {
        return false;
    }
    return std::all_of(token.begin(), token.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '.' || ch == '_' || ch == '-';
    });
}

bool IsValidIPv4(const std::string& addr)
{
    in_addr parsed {};
    return inet_pton(AF_INET, addr.c_str(), &parsed) == 1;
}

bool IsValidIPv6(const std::string& addr)
{
    in6_addr parsed {};
    return inet_pton(AF_INET6, addr.c_str(), &parsed) == 1;
}

auto LoadConfig(const std::string& path)
{
    using Result = decltype(std::make_optional(DaemonConfig{}));

    std::ifstream file(path);
    if (!file.is_open()) {
        log_error("Failed to open config file: " << path);
        return Result{};
    }

    const std::string content((std::istreambuf_iterator<char>(file)),
                              std::istreambuf_iterator<char>());
    DaemonConfigJson parsed;
    WPEFramework::Core::OptionalType<WPEFramework::Core::JSON::Error> error;
    if (!parsed.FromString(content, error)) {
        log_error("Invalid JSON in " << path << ": "
                  << (error.IsSet() ? error.Value().Message() : "parse failure"));
        return Result{};
    }

    DaemonConfig config;
    config.inward_port = parsed.inward.port.Value();
    config.certificate = parsed.inward.certificate.Value();
    config.private_key = parsed.inward.private_key.Value();
    config.enforce_egress_peers = parsed.enforce_egress_peers.IsSet()
                                      ? parsed.enforce_egress_peers.Value()
                                      : true;

    if (config.inward_port == 0 || config.certificate.empty() || config.private_key.empty()) {
        log_error("Invalid inward configuration in " << path);
        return Result{};
    }

    std::vector<uint16_t> used_ports = { config.inward_port };
    auto it = parsed.apps.Elements();
    while (it.Next()) {
        const AppConfigJson& item = it.Current();
        AppConfig app;
        app.app_id = item.app_id.Value();
        app.outward_address = item.outward_address.Value();
        app.outward_address_v4 = item.outward_address_v4.Value();
        app.outward_port = item.outward_port.Value();

        if (!IsValidIdToken(app.app_id) || app.outward_port == 0 ||
            app.outward_address_v4.empty() || !IsValidIPv4(app.outward_address_v4)) {
            log_error("Invalid app configuration entry in config");
            return Result{};
        }
        if (!app.outward_address.empty() && !IsValidIPv6(app.outward_address)) {
            log_error("Invalid IPv6 outwardAddress in config");
            return Result{};
        }
        const bool duplicate_id = std::any_of(config.apps.begin(), config.apps.end(),
                                              [&app](const AppConfig& existing) {
                                                  return existing.app_id == app.app_id;
                                              });
        if (duplicate_id) {
            log_error("Duplicate appId in config");
            return Result{};
        }
        if (std::find(used_ports.begin(), used_ports.end(), app.outward_port) != used_ports.end()) {
            log_error("Duplicate port in config");
            return Result{};
        }

        used_ports.push_back(app.outward_port);
        config.apps.push_back(std::move(app));
    }

    if (config.apps.empty()) {
        log_error("No apps configured in config");
        return Result{};
    }

    return std::make_optional(std::move(config));
}

struct ContainerIdentity {
    pid_t pid = 0;
    uint64_t pid_ns_inode = 0;
    uint64_t net_ns_inode = 0;
};

std::optional<uint64_t> ReadNamespaceInode(pid_t pid, const char* ns_name)
{
    struct stat st {};
    const std::string path = "/proc/" + std::to_string(pid) + "/ns/" + ns_name;
    if (stat(path.c_str(), &st) != 0) {
        return std::nullopt;
    }
    return static_cast<uint64_t>(st.st_ino);
}

auto ResolveContainerIdentity(const std::string& app_id,
                              const std::string& instance_id)
{
    using Result = decltype(std::make_optional(ContainerIdentity{}));

    if (!IsValidIdToken(app_id) || !IsValidIdToken(instance_id)) {
        return Result{};
    }

    pid_t pid = 0;

    // 1. Check /tmp/ralf/<instance_id>/container.pid (works if PrivateTmp=no)
    {
        const std::filesystem::path ralf_dir = std::filesystem::path("/tmp/ralf") / instance_id;
        std::ifstream pid_file(ralf_dir / "container.pid");
        std::ifstream cfg_file(ralf_dir / "config.json");
        if (pid_file.is_open() && cfg_file.is_open()) {
            const std::string cfg_raw((std::istreambuf_iterator<char>(cfg_file)),
                                      std::istreambuf_iterator<char>());
            OciConfigJson oci_config;
            if (oci_config.FromString(cfg_raw) && oci_config.hostname.Value() == app_id) {
                long parsed_pid = 0;
                if (pid_file >> parsed_pid && parsed_pid > 0) {
                    pid = static_cast<pid_t>(parsed_pid);
                    log_debug("Resolved container PID from /tmp/ralf: " << pid);
                }
            } else {
                log_error("Hostname in config.json does not match app_id: " << app_id);
            }
        } else {
            log_error("Could not open /tmp/ralf/" << instance_id << "/container.pid or config.json");
        }
    }

    // 2. Check /run/rdk/crun/<prefix>_<app_id>_<instance_prefix>/status
    // /run/rdk/crun/com.rdk.dac.apps_com.rdkcentral.refui_5a7badd3-c729-48b1-b8d0-2a/status
    // /run/rdk/crun/com.rdk.dac.apps_com.rdkcentral.nativeplayer_1eec293c-6b8e-4036-/status
    // total it will always be 64 characters for the directory name pattern
    if (pid <= 0) {
        const std::filesystem::path root_path = std::filesystem::path("/run/rdk/crun/");
        const std::string prefix = "com.rdk.dac.apps_" + app_id + "_";
        const size_t fill_length = prefix.size() < 64 ? (64 - prefix.size()) : 0;
        const std::string needle = prefix + instance_id.substr(0, std::min(instance_id.size(), fill_length));
        log_debug("Looking for container directory with needle: " << needle);

        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(root_path, ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            if (entry.path().filename().string().find(needle) == std::string::npos) {
                continue;
            }
            std::ifstream sf(entry.path() / "status");
            if (!sf.is_open()) {
                continue;
            }
            log_debug("Reading status file: " << (entry.path() / "status"));
            const std::string raw((std::istreambuf_iterator<char>(sf)),
                                  std::istreambuf_iterator<char>());
            CrunStatusJson status;
            if (!status.FromString(raw) || status.bundle.Value().find(instance_id) == std::string::npos) {
                continue;
            }

            const uint32_t candidate_pid = status.pid.Value();
            if (candidate_pid == 0 || candidate_pid > INT32_MAX) {
                log_debug("Invalid PID in crun status file");
                continue;
            }
            pid = static_cast<pid_t>(candidate_pid);
            log_debug("Resolved container PID from /run/rdk/crun: " << pid);
            break;
        }
    }

    if (pid <= 0) {
        log_error("Container identity not found for app " << app_id << " instance " << instance_id);
        return Result{};
    }

    const auto pid_ns = ReadNamespaceInode(pid, "pid");
    const auto net_ns = ReadNamespaceInode(pid, "net");
    if (!pid_ns || !net_ns) {
        log_error("Failed to read namespaces for container pid " << pid);
        return Result{};
    }

    return std::make_optional(ContainerIdentity{pid, *pid_ns, *net_ns});
}

std::optional<pid_t> FindSocketOwnerPid(uint16_t local_port, uint16_t peer_port)
{
    static constexpr const char* kProcNetFiles[] = {"/proc/net/tcp", "/proc/net/tcp6"};
    for (const char* path : kProcNetFiles) {
        std::ifstream file(path);
        if (!file.is_open()) {
            continue;
        }
        std::string line;
        std::getline(file, line);
        while (std::getline(file, line)) {
            std::istringstream iss(line);
            std::string sl;
            std::string local_addr;
            std::string rem_addr;
            std::string state;
            std::string tx_rx;
            std::string tr_tm;
            std::string retrnsmt;
            unsigned int uid = 0;
            unsigned int timeout = 0;
            uint64_t inode = 0;
            if (!(iss >> sl >> local_addr >> rem_addr >> state >> tx_rx
                      >> tr_tm >> retrnsmt >> uid >> timeout >> inode)) {
                continue;
            }
            if (state != "01" || inode == 0) {
                continue;
            }
            const size_t lcolon = local_addr.rfind(':');
            const size_t rcolon = rem_addr.rfind(':');
            if (lcolon == std::string::npos || rcolon == std::string::npos) {
                continue;
            }
            const auto lport = static_cast<uint16_t>(std::stoul(local_addr.substr(lcolon + 1), nullptr, 16));
            const auto rport = static_cast<uint16_t>(std::stoul(rem_addr.substr(rcolon + 1), nullptr, 16));
            if (lport != peer_port || rport != local_port) {
                continue;
            }

            const std::string target = "socket:[" + std::to_string(inode) + "]";
            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator("/proc", ec)) {
                if (!entry.is_directory(ec)) {
                    continue;
                }
                const std::string name = entry.path().filename().string();
                if (!std::all_of(name.begin(), name.end(), ::isdigit)) {
                    continue;
                }
                const auto fd_dir = entry.path() / "fd";
                for (const auto& fd_entry : std::filesystem::directory_iterator(fd_dir, ec)) {
                    const auto link = std::filesystem::read_symlink(fd_entry.path(), ec);
                    if (!ec && link.string() == target) {
                        return static_cast<pid_t>(std::stol(name));
                    }
                }
            }
        }
    }
    return std::nullopt;
}

bool VerifyContainerPeer(int fd, const ContainerIdentity& expected)
{
    if (fd < 0) {
        return false;
    }
    sockaddr_storage local_addr {};
    socklen_t local_len = sizeof(local_addr);
    sockaddr_storage peer_addr {};
    socklen_t peer_len = sizeof(peer_addr);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&local_addr), &local_len) != 0 ||
        getpeername(fd, reinterpret_cast<sockaddr*>(&peer_addr), &peer_len) != 0) {
        return false;
    }

    uint16_t local_port = 0;
    uint16_t peer_port = 0;
    if (local_addr.ss_family == AF_INET && peer_addr.ss_family == AF_INET) {
        local_port = ntohs(reinterpret_cast<const sockaddr_in*>(&local_addr)->sin_port);
        peer_port = ntohs(reinterpret_cast<const sockaddr_in*>(&peer_addr)->sin_port);
    } else if (local_addr.ss_family == AF_INET6 && peer_addr.ss_family == AF_INET6) {
        local_port = ntohs(reinterpret_cast<const sockaddr_in6*>(&local_addr)->sin6_port);
        peer_port = ntohs(reinterpret_cast<const sockaddr_in6*>(&peer_addr)->sin6_port);
    } else {
        return false;
    }

    const auto peer_pid = FindSocketOwnerPid(local_port, peer_port);
    if (!peer_pid) {
        return false;
    }

    const auto peer_pid_ns = ReadNamespaceInode(*peer_pid, "pid");
    const auto peer_net_ns = ReadNamespaceInode(*peer_pid, "net");
    return peer_pid_ns && peer_net_ns &&
           *peer_pid_ns == expected.pid_ns_inode &&
           *peer_net_ns == expected.net_ns_inode;
}

int IngressCallback(lws* wsi, enum lws_callback_reasons reason, void* /*user*/, void* in, size_t len)
{
    const auto* proto = lws_get_protocol(wsi);
    auto* ingress = proto != nullptr ? static_cast<IngressEndpoint*>(proto->user) : nullptr;
    if (ingress == nullptr) {
        return 0;
    }

    switch (reason) {
        case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION: {
            std::lock_guard<std::mutex> lock(ingress->mutex);
            if (ingress->active_client != nullptr) {
                log_debug("Rejecting duplicate controlMgr WSS connection");
                return -1;
            }
            break;
        }
        case LWS_CALLBACK_ESTABLISHED: {
            {
                std::lock_guard<std::mutex> lock(ingress->mutex);
                if (ingress->active_client != nullptr && ingress->active_client != wsi) {
                    return -1;
                }
                ingress->active_client = wsi;
                ingress->audio_frames_received = 0;
                ingress->audio_bytes_received = 0;
            }
            log_info("controlMgr WSS session established");
            SetUpstreamConnected(*ingress->shared, true);
            break;
        }
        case LWS_CALLBACK_RECEIVE: {
            {
                std::lock_guard<std::mutex> lock(ingress->mutex);
                if (ingress->active_client != wsi) {
                    return -1;
                }
            }
            if (lws_frame_is_binary(wsi) != 0 && in != nullptr && len > 0) {
                ingress->audio_frames_received++;
                ingress->audio_bytes_received += len;
                PublishAudio(*ingress->shared, static_cast<const uint8_t*>(in), len);
            }
            break;
        }
        case LWS_CALLBACK_CLOSED: {
            bool was_active = false;
            {
                std::lock_guard<std::mutex> lock(ingress->mutex);
                if (ingress->active_client == wsi) {
                    ingress->active_client = nullptr;
                    was_active = true;
                }
            }
            if (was_active) {
                SetUpstreamConnected(*ingress->shared, false);
                log_info("controlMgr WSS session metrics: Rx frames=" << ingress->audio_frames_received
                         << " Rx bytes=" << ingress->audio_bytes_received);
                log_info("controlMgr WSS session closed");
            }
            break;
        }
        default:
            break;
    }
    return 0;
}

int AppCallback(lws* wsi, enum lws_callback_reasons reason, void* /*user*/, void* in, size_t len)
{
    const auto* proto = lws_get_protocol(wsi);
    auto* app = proto != nullptr ? static_cast<AppEndpoint*>(proto->user) : nullptr;
    if (app == nullptr) {
        return 0;
    }

    switch (reason) {
        case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION: {
            bool enforce_peers = true;
            std::string active_app;
            std::string active_instance;
            {
                std::lock_guard<std::mutex> state_lock(app->shared->mutex);
                enforce_peers = app->shared->enforce_egress_peers;
                active_app = app->shared->active_app_id;
                active_instance = app->shared->active_instance_id;
            }

            if (enforce_peers && (active_app != app->config.app_id || active_instance.empty())) {
                log_debug("Rejecting connection for inactive app " << app->config.app_id);
                return -1;
            }

            {
                std::lock_guard<std::mutex> lock(app->mutex);
                if (app->client != nullptr) {
                    log_debug("Rejecting duplicate app connection for " << app->config.app_id);
                    return -1;
                }
            }

            if (enforce_peers) {
                const int fd = lws_get_socket_fd(wsi);
                const auto identity = ResolveContainerIdentity(app->config.app_id, active_instance);
                if (!identity || !VerifyContainerPeer(fd, *identity)) {
                    log_error("Rejected unauthenticated peer on egress port for " << app->config.app_id);
                    return -1;
                }
                std::lock_guard<std::mutex> lock(app->mutex);
                app->pending_instance_id = active_instance;
            }
            break;
        }
        case LWS_CALLBACK_ESTABLISHED: {
            {
                std::lock_guard<std::mutex> state_lock(app->shared->mutex);
                std::lock_guard<std::mutex> lock(app->mutex);
                if (app->client != nullptr && app->client != wsi) {
                    return -1;
                }
                if (app->shared->enforce_egress_peers) {
                    if (app->shared->active_app_id != app->config.app_id ||
                        app->pending_instance_id.empty() ||
                        app->pending_instance_id != app->shared->active_instance_id) {
                        app->pending_instance_id.clear();
                        return -1;
                    }
                    app->client_instance_id = std::move(app->pending_instance_id);
                    app->pending_instance_id.clear();
                } else {
                    app->client_instance_id.clear();
                    app->pending_instance_id.clear();
                }
                app->client = wsi;
                app->close_client = false;
                app->audio_frames_sent = 0;
                app->audio_bytes_sent = 0;
                app->audio_frames_dropped = 0;
                app->audio_bytes_dropped = 0;
                app->sync_pending = true;
                app->sync_request_buffer.clear();
                app->queue.clear();
                app->queued_bytes = 0;
            }
            log_info("App client connected for " << app->config.app_id);
            lws_callback_on_writable(wsi);
            break;
        }
        case LWS_CALLBACK_RECEIVE: {
            if (lws_frame_is_binary(wsi) == 0 && (in != nullptr || len == 0)) {
                std::lock_guard<std::mutex> lock(app->mutex);
                if (len > kMaxSyncRequestBytes - app->sync_request_buffer.size()) {
                    app->sync_request_buffer.clear();
                    log_error("Oversized SYNC_REQ text message for app " << app->config.app_id);
                    return -1;
                }
                if (len > 0) {
                    app->sync_request_buffer.append(static_cast<const char*>(in), len);
                } else if (app->sync_request_buffer.empty()) {
                    break;
                }

                if (lws_remaining_packet_payload(wsi) != 0 || lws_is_final_fragment(wsi) == 0) {
                    break;
                }

                SyncRequestJson request;
                const std::string payload = std::move(app->sync_request_buffer);
                app->sync_request_buffer.clear();
                if (request.FromString(payload) && request.type.Value() == "SYNC_REQ") {
                    app->sync_pending = true;
                    lws_callback_on_writable(wsi);
                }
            }
            break;
        }
        case LWS_CALLBACK_SERVER_WRITEABLE: {
            std::lock_guard<std::mutex> state_lock(app->shared->mutex);
            std::lock_guard<std::mutex> app_lock(app->mutex);

            if (app->client != wsi) {
                return 0;
            }

            if (app->close_client) {
                log_info("Closing stale app instance connection for " << app->config.app_id);
                return -1;
            }

            bool is_active = (app->shared->active_app_id == app->config.app_id);
            if (app->shared->enforce_egress_peers) {
                const bool instance_matches = (!app->shared->active_instance_id.empty()) &&
                                              (app->client_instance_id == app->shared->active_instance_id);
                is_active = is_active && instance_matches;
                if (!is_active) {
                    log_info("Evicting non-active app instance " << app->client_instance_id
                             << " for " << app->config.app_id);
                    return -1;
                }
            }

            const bool can_stream = is_active && app->shared->upstream_connected;

            if (app->sync_pending) {
                SyncMessageJson message;
                message.type = "SYNC";
                message.version = 1;
                message.app_id = app->config.app_id;
                message.active = is_active;
                message.streaming = can_stream;
                message.epoch = app->shared->epoch;

                std::string serialized;
                if (message.ToString(serialized)) {
                    std::vector<unsigned char> buf(LWS_PRE + serialized.size());
                    std::memcpy(buf.data() + LWS_PRE, serialized.data(), serialized.size());
                    const int written = lws_write(wsi, buf.data() + LWS_PRE, serialized.size(), LWS_WRITE_TEXT);
                    if (written != static_cast<int>(serialized.size())) {
                        return -1;
                    }
                    app->sync_pending = false;
                    if (!app->queue.empty()) {
                        lws_callback_on_writable(wsi);
                    }
                }
                break;
            }

            if (!can_stream) {
                app->queue.clear();
                app->queued_bytes = 0;
                break;
            }

            if (!app->queue.empty()) {
                AudioFrame frame = std::move(app->queue.front());
                app->queue.pop_front();
                app->queued_bytes -= frame.bytes.size();

                std::vector<unsigned char> buf(LWS_PRE + frame.bytes.size());
                std::memcpy(buf.data() + LWS_PRE, frame.bytes.data(), frame.bytes.size());
                const int written = lws_write(wsi, buf.data() + LWS_PRE, frame.bytes.size(), LWS_WRITE_BINARY);
                if (written != static_cast<int>(frame.bytes.size())) {
                    return -1;
                }
                ++app->audio_frames_sent;
                app->audio_bytes_sent += frame.bytes.size();
                if (!app->queue.empty()) {
                    lws_callback_on_writable(wsi);
                }
            }
            break;
        }
        case LWS_CALLBACK_CLOSED:
        case LWS_CALLBACK_WSI_DESTROY: {
            std::lock_guard<std::mutex> lock(app->mutex);
            if (app->client == wsi) {
                uint64_t frames_in_queue = app->queue.size();
                uint64_t bytes_in_queue = app->queued_bytes;

                if (frames_in_queue > 0) {
                    log_info("Dropping " << frames_in_queue << " frames (" << bytes_in_queue
                             << " bytes) still queued at app disconnection for " << app->config.app_id);
                    app->audio_frames_dropped += frames_in_queue;
                    app->audio_bytes_dropped += bytes_in_queue;
                }

                log_info("Audio session metrics for " << app->config.app_id
                         << ": Tx frames=" << app->audio_frames_sent
                         << " Tx bytes=" << app->audio_bytes_sent
                         << " dropped frames=" << app->audio_frames_dropped
                         << " dropped bytes=" << app->audio_bytes_dropped
                         << " (drop rate: " << (app->audio_frames_dropped > 0 ?
                             std::to_string(100.0 * app->audio_frames_dropped /
                             (app->audio_frames_sent + app->audio_frames_dropped)) : "0")
                         << "%)");

                app->client = nullptr;
                app->client_instance_id.clear();
                app->pending_instance_id.clear();
                app->close_client = false;
                app->sync_request_buffer.clear();
                app->queue.clear();
                app->queued_bytes = 0;
                log_info("App client disconnected for " << app->config.app_id);
            } else if (app->client == nullptr) {
                app->pending_instance_id.clear();
            }
            break;
        }
        default:
            break;
    }
    return 0;
}

void SignalHandler(int) { g_running = 0; }

void CleanupResources(SharedState& shared, std::unique_ptr<LifecycleWatcher>& lifecycle, lws_context*& context)
{
    lifecycle.reset();
    {
        std::lock_guard<std::mutex> lock(shared.mutex);
        shared.lws_ctx = nullptr;
    }
    if (context != nullptr) {
        lws_context_destroy(context);
        context = nullptr;
    }
}

struct ScopedFd {
    int fd = -1;
    explicit ScopedFd(int f) noexcept : fd(f) {}
    ~ScopedFd() {
        if (fd >= 0) {
            close(fd);
        }
    }
    int get() const noexcept { return fd; }
    explicit operator bool() const noexcept { return fd >= 0; }
    int release() noexcept {
        int tmp = fd;
        fd = -1;
        return tmp;
    }

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
};

using ScopedFile = std::unique_ptr<FILE, decltype(&fclose)>;

bool EqualsIgnoreCase(std::string_view a, std::string_view b)
{
    return (a.size() == b.size() &&
            std::equal(a.begin(), a.end(), b.begin(), [](unsigned char c1, unsigned char c2) {
                return std::tolower(c1) == std::tolower(c2);
            }));
}

std::string_view Unquote(std::string_view val)
{
    if (val.size() >= 2 &&
        ((val.front() == '"' && val.back() == '"') ||
         (val.front() == '\'' && val.back() == '\''))) {
        val.remove_prefix(1);
        val.remove_suffix(1);
    }
    return val;
}

bool IsAnyBindMountedInMountInfo(std::initializer_list<std::string_view> target_paths)
{
    ScopedFile fp(fopen("/proc/self/mountinfo", "re"), &fclose);
    if (!fp) {
        log_error("Failed to open /proc/self/mountinfo: " << strerror(errno));
        return true;
    }

    char line[1024];
    while (fgets(line, sizeof(line), fp.get()) != nullptr) {
        std::string_view sv(line);
        size_t pos = 0;
        int field = 0;

        while (pos < sv.size()) {
            size_t space = sv.find(' ', pos);
            if (space == std::string_view::npos) {
                space = sv.size();
            }

            if (field == 4) { // 5th space-delimited field (0-indexed 4) is mount_point
                std::string_view mount_point = sv.substr(pos, space - pos);
                for (std::string_view target : target_paths) {
                    if (mount_point == target) {
                        log_error(target << " is bind-mounted in mountinfo; rejecting");
                        return true; // fp closed automatically by ScopedFile
                    }
                }
                break;
            }

            pos = space + 1;
            ++field;
        }
    }

    return false;
}

}    // namespace

bool IsDevCommunityBuild()
{
    constexpr const char* device_prop_file = "/etc/device.properties";
    constexpr const char* parent_dir = "/etc";

    // 1. Open file atomically rejecting symlinks on device.properties
    ScopedFd fd(open(device_prop_file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (!fd) {
        log_error("Failed to open " << device_prop_file << ": " << strerror(errno));
        return false;
    }

    // 2. Verify regular file & check kernel mount-root attribute
    struct statx stx {};
    if (statx(fd.get(), "", AT_EMPTY_PATH, STATX_TYPE | STATX_BASIC_STATS, &stx) != 0) {
        log_error("Failed to statx " << device_prop_file << ": " << strerror(errno));
        return false;
    }

    if (!S_ISREG(stx.stx_mode)) {
        log_error(device_prop_file << " is not a regular file");
        return false;
    }

#ifdef STATX_ATTR_MOUNT_ROOT
    if ((stx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) &&
        (stx.stx_attributes & STATX_ATTR_MOUNT_ROOT)) {
        log_error(device_prop_file << " is a mount point; rejecting");
        return false;
    }
#endif

    // 3. Open /etc atomically rejecting symlinks on parent directory & verify same filesystem
    {
        ScopedFd dir_fd(open(parent_dir, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!dir_fd) {
            log_error("Failed to open " << parent_dir << " (possible symlink): " << strerror(errno));
            return false;
        }

        struct statx dir_stx {};
        if (statx(dir_fd.get(), "", AT_EMPTY_PATH, STATX_BASIC_STATS, &dir_stx) != 0 ||
            stx.stx_dev_major != dir_stx.stx_dev_major ||
            stx.stx_dev_minor != dir_stx.stx_dev_minor) {
            log_error(device_prop_file << " device mismatch with " << parent_dir);
            return false;
        }
    }

    // 4. Single-pass check in /proc/self/mountinfo for both /etc/device.properties and /etc
    if (IsAnyBindMountedInMountInfo({device_prop_file, parent_dir})) {
        return false;
    }

    // 5. Transfer fd ownership to ScopedFile safely
    FILE* raw_fp = fdopen(fd.get(), "r");
    if (!raw_fp) {
        log_error("fdopen failed for " << device_prop_file << ": " << strerror(errno));
        return false; // fd remains owned by ScopedFd and closes automatically
    }
    fd.release(); // Ownership successfully transferred to raw_fp
    ScopedFile fp(raw_fp, &fclose);

    bool is_community = false;
    bool is_dev = false;
    bool found_community = false;
    bool found_build_type = false;

    char buf[512];
    while (!(found_community && found_build_type) && fgets(buf, sizeof(buf), fp.get()) != nullptr) {
        std::string_view sv(buf);

        while (!sv.empty() && (sv.back() == '\n' || sv.back() == '\r')) {
            sv.remove_suffix(1);
        }

        if (sv.empty() || sv.front() == '#') {
            continue;
        }

        size_t eq_pos = sv.find('=');
        if (eq_pos == std::string_view::npos) {
            continue;
        }

        std::string_view key = sv.substr(0, eq_pos);
        std::string_view val = Unquote(sv.substr(eq_pos + 1));

        if (key == "COMMUNITY_BUILDS") {
            log_info("COMMUNITY_BUILDS: " << val);
            is_community = EqualsIgnoreCase(val, "true");
            found_community = true;
            if (!is_community) {
                break;
            }
        } else if (key == "BUILD_TYPE") {
            log_info("BUILD_TYPE: " << val);
            is_dev = EqualsIgnoreCase(val, "dev");
            found_build_type = true;
            if (!is_dev) {
                break;
            }
        }
    }

    return is_community && is_dev;
}

enum ErrorCode {
    ERROR_NONE = 0,
    ERROR_CONFIG = 2,
    ERROR_INGRESS = 3,
    ERROR_APP = 4,
    ERROR_LIFECYCLE = 5
};

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    std::signal(SIGINT, SignalHandler);
    std::signal(SIGTERM, SignalHandler);

    log_info("softmic-daemon v" << PROJECT_VERSION);

    // PoC implementation; prevent functionality if not running on a community device or not dev build.
    if (!IsDevCommunityBuild()) {
        log_info("Not a community device or not a DEV build; exit gracefully.");
        return ERROR_NONE;
    }

    if (std::getenv("THUNDER_ACCESS") == nullptr) {
        log_error("THUNDER_ACCESS environment variable is not set (e.g: THUNDER_ACCESS=127.0.0.1:9998).");
        return ERROR_APP;
    }

    const std::string config_path = argc > 1 ? argv[1] : "/etc/softmic/softmic.json";
    auto config = LoadConfig(config_path);
    if (!config) {
        return ERROR_CONFIG;
    }

    lws_set_log_level(DebugLoggingEnabled() ? (LLL_ERR | LLL_WARN | LLL_NOTICE) : LLL_ERR, nullptr);

    SharedState shared;
    shared.enforce_egress_peers = config->enforce_egress_peers;
    log_info("Egress peer verification: " << (shared.enforce_egress_peers ? "enabled" : "disabled"));

    IngressEndpoint ingress(&shared);
    std::vector<std::unique_ptr<AppEndpoint>> apps;
    for (const auto& app_cfg : config->apps) {
        apps.push_back(std::make_unique<AppEndpoint>(app_cfg, &shared));
        shared.apps.push_back(apps.back().get());
    }

    lws_context_creation_info ctx_info {};
    ctx_info.options = LWS_SERVER_OPTION_EXPLICIT_VHOSTS |
                       LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;

    lws_context* context = lws_create_context(&ctx_info);
    if (context == nullptr) {
        log_error("Failed to create libwebsockets context");
        return ERROR_INGRESS;
    }
    {
        std::lock_guard<std::mutex> lock(shared.mutex);
        shared.lws_ctx = context;
    }

    std::unique_ptr<LifecycleWatcher> lifecycle;

    const lws_protocols ingress_protocols[] = {
        { "aows-ingress", IngressCallback, 0, 16384, 0, &ingress, 0 },
        { nullptr, nullptr, 0, 0, 0, nullptr, 0 }
    };
    lws_context_creation_info ingress_vhost_info {};
    ingress_vhost_info.port = config->inward_port;
    ingress_vhost_info.iface = "127.0.0.1";
    ingress_vhost_info.protocols = ingress_protocols;
    ingress_vhost_info.vhost_name = "ingress-wss";
    ingress_vhost_info.ssl_cert_filepath = config->certificate.c_str();
    ingress_vhost_info.ssl_private_key_filepath = config->private_key.c_str();
    ingress_vhost_info.options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;

    ingress.vhost = lws_create_vhost(context, &ingress_vhost_info);
    if (ingress.vhost == nullptr) {
        log_error("Failed to start TLS ingress vhost on 127.0.0.1:" << config->inward_port);
        CleanupResources(shared, lifecycle, context);
        return ERROR_INGRESS;
    }
    log_info("Listening for controlMgr WSS on 127.0.0.1:" << config->inward_port << " (TLS enforced)");

    std::vector<std::array<lws_protocols, 2>> app_protocol_tables(apps.size());
    for (size_t i = 0; i < apps.size(); ++i) {
        app_protocol_tables[i][0] = lws_protocols{
            "softmic-egress", AppCallback, 0, 16384, 0, apps[i].get(), 0
        };
        app_protocol_tables[i][1] = lws_protocols{
            nullptr, nullptr, 0, 0, 0, nullptr, 0
        };

        lws_context_creation_info app_vhost_v4 {};
        app_vhost_v4.port = apps[i]->config.outward_port;
        app_vhost_v4.iface = apps[i]->config.outward_address_v4.c_str();
        app_vhost_v4.protocols = app_protocol_tables[i].data();
        app_vhost_v4.vhost_name = apps[i]->vhost_name_v4.c_str();
#ifdef LWS_WITH_IPV6
        app_vhost_v4.options = LWS_SERVER_OPTION_DISABLE_IPV6;
#endif

        apps[i]->vhost_v4 = lws_create_vhost(context, &app_vhost_v4);
        if (apps[i]->vhost_v4 == nullptr) {
            log_error("Failed to start IPv4 WS egress vhost for app " << apps[i]->config.app_id
                      << " on " << apps[i]->config.outward_address_v4 << ':' << apps[i]->config.outward_port);
            CleanupResources(shared, lifecycle, context);
            return ERROR_APP;
        }

#ifdef LWS_WITH_IPV6
        if (!apps[i]->config.outward_address.empty()) {
            lws_context_creation_info app_vhost_v6 {};
            app_vhost_v6.port = apps[i]->config.outward_port;
            app_vhost_v6.iface = apps[i]->config.outward_address.c_str();
            app_vhost_v6.protocols = app_protocol_tables[i].data();
            app_vhost_v6.vhost_name = apps[i]->vhost_name_v6.c_str();

            apps[i]->vhost_v6 = lws_create_vhost(context, &app_vhost_v6);
            if (apps[i]->vhost_v6 == nullptr) {
                log_error("Failed to start IPv6 WS egress vhost for app " << apps[i]->config.app_id
                          << " on [" << apps[i]->config.outward_address << "]:" << apps[i]->config.outward_port);
                CleanupResources(shared, lifecycle, context);
                return ERROR_APP;
            }
        }
#endif
        log_info("Listening for app " << apps[i]->config.app_id << " on "
                 << apps[i]->config.outward_address_v4 << ':' << apps[i]->config.outward_port << " (plain WS)");
    }

    while (g_running != 0 &&
           (!IsPluginActivated("org.rdk.LifecycleManager") ||
            !IsPluginActivated("org.rdk.AppManager"))) {
        log_info("Waiting for LifecycleManager and AppManager to activate...");
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    if (g_running == 0) {
        CleanupResources(shared, lifecycle, context);
        return ERROR_NONE;
    }

    lifecycle = std::make_unique<LifecycleWatcher>(shared);
    if (!lifecycle->Start()) {
        log_error("Failed to start lifecycle watcher");
        CleanupResources(shared, lifecycle, context);
        return ERROR_LIFECYCLE;
    }
    log_info("LifecycleManager subscription active, Entering main event loop");

    std::thread lifecycle_worker([&shared, lifecycle = std::move(lifecycle)]() mutable {
        bool lifecycle_recovery = false;
        while (g_running != 0) {
            const bool lifecycle_plugins_active =
                IsPluginActivated("org.rdk.LifecycleManager") &&
                IsPluginActivated("org.rdk.AppManager");

            if (!lifecycle_plugins_active) {
                if (!lifecycle_recovery) {
                    log_error("LifecycleManager or AppManager unavailable; clearing active route");
                    lifecycle.reset();
                    {
                        std::lock_guard<std::mutex> lock(shared.mutex);
                        ClearActiveRouteLocked(shared);
                    }
                    lifecycle_recovery = true;
                }
            } else if (lifecycle_recovery) {
                lifecycle = std::make_unique<LifecycleWatcher>(shared);
                if (lifecycle->Start()) {
                    log_info("LifecycleManager subscription restored and active route snapshot refreshed");
                    lifecycle_recovery = false;
                } else {
                    lifecycle.reset();
                    {
                        std::lock_guard<std::mutex> lock(shared.mutex);
                        ClearActiveRouteLocked(shared);
                    }
                    log_error("Lifecycle recovery failed; retrying");
                }
            }

            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    });

    while (g_running != 0) {
        for (auto& app : apps) {
            std::lock_guard<std::mutex> lock(app->mutex);
            if (app->client != nullptr &&
                (app->close_client || app->sync_pending || !app->queue.empty())) {
                lws_callback_on_writable(app->client);
            }
        }
        const int result = lws_service(context, 0);
        if (result < 0 && g_running != 0) {
            log_error("libwebsockets service loop failed: " << result);
            g_running = 0;
            lifecycle_worker.join();
            CleanupResources(shared, lifecycle, context);
            return ERROR_INGRESS;
        }
    }

    log_info("Stopping softmic-daemon");
    lifecycle_worker.join();
    CleanupResources(shared, lifecycle, context);
    return ERROR_NONE;
}
