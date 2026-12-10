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

#include <algorithm>
#include <array>
#include <atomic>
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
constexpr uint32_t kLifecycleSubscribeTimeoutMs = 5000;
constexpr char kLifecycleCallsign[] = "org.rdk.LifecycleManager.1";
constexpr char kAppManagerCallsign[] = "org.rdk.AppManager.1";
volatile std::sig_atomic_t g_running = 1;

struct AppConfig {
    std::string app_id;
    std::string outward_address;
    std::string outward_address_v4;
    uint16_t outward_port = 0;
};

struct DaemonConfig {
    bool enforce_egress_peers = true;
    uint16_t inward_port = 0;
    std::string certificate;
    std::string private_key;
    std::vector<AppConfig> apps;
};

struct AudioFrame {
    std::vector<uint8_t> bytes;
};

struct AppEndpoint;

struct SharedState {
    std::mutex mutex;
    lws_context* lws_ctx = nullptr;
    bool enforce_egress_peers = true;
    std::string active_app_id;
    std::string active_instance_id;
    bool upstream_connected = false;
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
    bool sync_pending = true;
};

struct IngressEndpoint {
    explicit IngressEndpoint(SharedState* shared_state) : shared(shared_state) {}

    SharedState* shared;
    lws_vhost* vhost = nullptr;
    std::mutex mutex;
    lws* active_client = nullptr;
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
    std::lock_guard<std::mutex> state_lock(state.mutex);
    for (AppEndpoint* app : state.apps) {
        std::lock_guard<std::mutex> lock(app->mutex);
        app->sync_pending = true;
        app->queue.clear();
        app->queued_bytes = 0;
        if (state.enforce_egress_peers &&
            app->client != nullptr &&
            (state.active_app_id != app->config.app_id ||
             app->client_instance_id != state.active_instance_id)) {
            app->close_client = true;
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
            std::lock_guard<std::mutex> lock(app->mutex);
            if (app->client == nullptr || app->close_client) {
                continue;
            }
            if (state.enforce_egress_peers &&
                (state.active_instance_id.empty() ||
                 app->client_instance_id != state.active_instance_id)) {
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
    }
    MarkSyncPending(state);
    log_debug("Upstream connection state changed to " << (connected ? "connected" : "disconnected"));
}

bool ApplyLifecycleStateLocked(SharedState& state,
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
        log_debug("Lifecycle state changed for app " << app_id << " to " << new_state);
        ++state.epoch;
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
        Add(_T("enforceEgressPeers"), &enforce_egress_peers);
        Add(_T("inward"), &inward);
        Add(_T("apps"), &apps);
    }
    WPEFramework::Core::JSON::Boolean enforce_egress_peers;
    InwardConfigJson inward;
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

        constexpr int kMaxSnapshotAttempts = 5;
        for (int attempt = 1; attempt <= kMaxSnapshotAttempts && g_running != 0; ++attempt) {
            const SnapshotResult snap = SeedActiveAppSnapshot();
            if (snap == SnapshotResult::kApplied) {
                return true;
            }
            if (snap == SnapshotResult::kFailed) {
                log_error("AppManager.getLoadedApps snapshot failed on attempt " << attempt);
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return g_running == 0;
    }

 private:
    enum class SnapshotResult {
        kApplied,
        kRetry,
        kFailed
    };

    SnapshotResult SeedActiveAppSnapshot() {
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
            return SnapshotResult::kFailed;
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

        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(state_.mutex);
            if (state_.lifecycle_events != start_events) {
                log_debug("Discarding stale getLoadedApps snapshot; live lifecycle event arrived in flight");
                return SnapshotResult::kRetry;
            }
            if (!found_app_id.empty()) {
                changed = ApplyLifecycleStateLocked(state_, found_app_id, found_instance_id, found_state);
            }
        }

        if (!found_app_id.empty()) {
            log_info("Seeded active app from snapshot: " << found_app_id);
        }
        if (changed) {
            MarkSyncPending(state_);
        }
        return SnapshotResult::kApplied;
    }

    void OnLifecycleChanged(const LifecycleNotification& notification) {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(state_.mutex);
            ++state_.lifecycle_events;
            changed = ApplyLifecycleStateLocked(state_,
                                                notification.app_id.Value(),
                                                notification.app_instance_id.Value(),
                                                notification.new_state.Value());
        }
        log_info("Lifecycle state changed for app " << notification.app_id.Value()
                 << " to " << notification.new_state.Value());
        if (changed) {
            MarkSyncPending(state_);
        }
    }

    SharedState& state_;
    WPEFramework::JSONRPC::LinkTypeWPEFramework::Core::JSON::IElement link_;
};

struct ContainerIdentity {
    pid_t pid = 0;
    uid_t uid = 0;
};

using ContainerIdentityOpt = std::optional<ContainerIdentity>;

ContainerIdentityOpt ResolveContainerIdentity(const std::string& app_id, const std::string& instance_id)
{
    std::error_code ec;
    const std::filesystem::path crun_root("/run/rdk/crun");
    if (!std::filesystem::exists(crun_root, ec)) {
        return std::nullopt;
    }

    const std::string app_token = "_" + app_id + "_";
    for (const auto& entry : std::filesystem::directory_iterator(crun_root, ec)) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        const std::string dir_name = entry.path().filename().string();
        if (dir_name.find(app_token) == std::string::npos) {
            continue;
        }

        std::ifstream status_file(entry.path() / "status");
        if (!status_file) {
            continue;
        }
        const std::string serialized((std::istreambuf_iterator<char>(status_file)),
                                     std::istreambuf_iterator<char>());
        CrunStatusJson status;
        if (!status.FromString(serialized) || !status.pid.IsSet() || status.pid.Value() <= 1) {
            continue;
        }
        if (!instance_id.empty() &&
            (!status.bundle.IsSet() || status.bundle.Value().find(instance_id) == std::string::npos)) {
            continue;
        }

        const pid_t pid = static_cast<pid_t>(status.pid.Value());
        struct stat st {};
        const std::string proc_dir = "/proc/" + std::to_string(pid);
        if (::stat(proc_dir.c_str(), &st) == 0) {
            return ContainerIdentity{pid, st.st_uid};
        }
    }
    return std::nullopt;
}

std::string FormatProcIpv4Endpoint(const sockaddr_in& addr)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%08X:%04X", addr.sin_addr.s_addr, ntohs(addr.sin_port));
    return buf;
}

std::string FormatProcIpv6Endpoint(const sockaddr_in6& addr)
{
    uint32_t words[4];
    std::memcpy(words, addr.sin6_addr.s6_addr, sizeof(words));
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%08X%08X%08X%08X:%04X",
                  words[0], words[1], words[2], words[3], ntohs(addr.sin6_port));
    return buf;
}

bool MatchProcNetTcp(const std::string& proc_path,
                     const std::string& expected_local,
                     const std::string& expected_rem,
                     const std::string& expected_src_port_suffix,
                     uid_t expected_uid)
{
    std::ifstream proc_tcp(proc_path);
    if (!proc_tcp) {
        return false;
    }
    std::string line;
    std::getline(proc_tcp, line); // skip header
    while (std::getline(proc_tcp, line)) {
        std::istringstream iss(line);
        std::string sl, local_col, rem_col, st, tx_rx, tr_tm, retrnsmt;
        uid_t uid = 0;
        if (iss >> sl >> local_col >> rem_col >> st >> tx_rx >> tr_tm >> retrnsmt >> uid) {
            if (st != "01" || uid != expected_uid || rem_col != expected_rem) {
                continue;
            }
            if (local_col == expected_local ||
                (local_col.size() >= expected_src_port_suffix.size() &&
                 local_col.compare(local_col.size() - expected_src_port_suffix.size(),
                                   expected_src_port_suffix.size(), expected_src_port_suffix) == 0)) {
                return true;
            }
        }
    }
    return false;
}

bool VerifyContainerPeer(int fd, const ContainerIdentity& expected)
{
    sockaddr_storage local_addr {};
    sockaddr_storage peer_addr {};
    socklen_t local_len = sizeof(local_addr);
    socklen_t peer_len = sizeof(peer_addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&local_addr), &local_len) != 0 ||
        ::getpeername(fd, reinterpret_cast<sockaddr*>(&peer_addr), &peer_len) != 0) {
        return false;
    }

    if (local_addr.ss_family != peer_addr.ss_family) {
        return false;
    }

    const std::string pid_str = std::to_string(expected.pid);

    if (local_addr.ss_family == AF_INET) {
        const auto* local_in = reinterpret_cast<const sockaddr_in*>(&local_addr);
        const auto* peer_in = reinterpret_cast<const sockaddr_in*>(&peer_addr);

        char src_port[8];
        std::snprintf(src_port, sizeof(src_port), ":%04X", ntohs(peer_in->sin_port));

        return MatchProcNetTcp("/proc/" + pid_str + "/net/tcp",
                               FormatProcIpv4Endpoint(*peer_in),
                               FormatProcIpv4Endpoint(*local_in),
                               src_port,
                               expected.uid);
    }

    if (local_addr.ss_family == AF_INET6) {
        const auto* local_in6 = reinterpret_cast<const sockaddr_in6*>(&local_addr);
        const auto* peer_in6 = reinterpret_cast<const sockaddr_in6*>(&peer_addr);

        char src_port[8];
        std::snprintf(src_port, sizeof(src_port), ":%04X", ntohs(peer_in6->sin6_port));

        return MatchProcNetTcp("/proc/" + pid_str + "/net/tcp6",
                               FormatProcIpv6Endpoint(*peer_in6),
                               FormatProcIpv6Endpoint(*local_in6),
                               src_port,
                               expected.uid);
    }

    return false;
}

std::optional<DaemonConfig> LoadConfig(const std::string& path)
{
    std::ifstream input(path);
    if (!input) {
        log_error("Cannot open config " << path);
        return std::nullopt;
    }
    const std::string serialized((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    DaemonConfigJson parsed;
    if (!parsed.FromString(serialized) || !parsed.inward.port.IsSet() ||
            !parsed.inward.certificate.IsSet() || !parsed.inward.private_key.IsSet() ||
            !parsed.apps.IsSet() || parsed.apps.Length() == 0) {
        log_error("Invalid daemon config: malformed JSON or missing required fields");
        return std::nullopt;
    }

    DaemonConfig config;
    config.enforce_egress_peers = parsed.enforce_egress_peers.IsSet()
        ? parsed.enforce_egress_peers.Value()
        : true;
    config.inward_port = parsed.inward.port.Value();
    config.certificate = parsed.inward.certificate.Value();
    config.private_key = parsed.inward.private_key.Value();
    if (config.inward_port == 0 || config.certificate.empty() || config.private_key.empty()) {
        log_error("Invalid daemon config: inward port and TLS paths are required");
        return std::nullopt;
    }
    if (!std::filesystem::exists(config.certificate) || !std::filesystem::exists(config.private_key)) {
        log_error("Ingress TLS certificate or private key file does not exist");
        return std::nullopt;
    }

    auto app_iterator = parsed.apps.Elements();
    while (app_iterator.Next()) {
        const AppConfigJson& item = app_iterator.Current();
        if (!item.app_id.IsSet() || !item.outward_address_v4.IsSet() || !item.outward_port.IsSet() ||
                item.app_id.Value().empty() || item.outward_address_v4.Value().empty() ||
                item.outward_port.Value() == 0 || item.outward_port.Value() == config.inward_port) {
            log_error("Invalid daemon config: each app needs appId, outwardAddressV4, and distinct port");
            return std::nullopt;
        }
#ifdef LWS_WITH_IPV6
        if (!item.outward_address.IsSet() || item.outward_address.Value().empty()) {
            log_error("Invalid daemon config: outwardAddress is required when IPv6 is enabled");
            return std::nullopt;
        }
#endif
        const std::string app_id = item.app_id.Value();
        const uint16_t outward_port = item.outward_port.Value();
        const bool duplicate = std::any_of(
                config.apps.begin(), config.apps.end(),
                [&](const AppConfig& existing) {
                    return existing.app_id == app_id || existing.outward_port == outward_port;
                });
        if (duplicate) {
            log_error("Invalid daemon config: duplicate appId or outwardPort");
            return std::nullopt;
        }
        config.apps.push_back(AppConfig{
            app_id,
            item.outward_address.IsSet() ? item.outward_address.Value() : std::string(),
            item.outward_address_v4.Value(),
            outward_port
        });
    }
    return config;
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
                app->sync_pending = true;
                app->queue.clear();
                app->queued_bytes = 0;
            }
            log_info("App client connected for " << app->config.app_id);
            lws_callback_on_writable(wsi);
            break;
        }
        case LWS_CALLBACK_RECEIVE: {
            if (lws_frame_is_binary(wsi) == 0 && in != nullptr && len > 0) {
                SyncRequestJson request;
                if (request.FromString(std::string(static_cast<const char*>(in), len)) &&
                        request.type.Value() == "SYNC_REQ") {
                    std::lock_guard<std::mutex> lock(app->mutex);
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
                app->client = nullptr;
                app->client_instance_id.clear();
                app->pending_instance_id.clear();
                app->close_client = false;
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

}    // namespace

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

    while (g_running != 0) {
        for (auto& app : apps) {
            std::lock_guard<std::mutex> lock(app->mutex);
            if (app->client != nullptr &&
                (app->close_client || app->sync_pending || !app->queue.empty())) {
                lws_callback_on_writable(app->client);
            }
        }
        lws_service(context, 0);
    }

    log_info("Stopping softmic-daemon");
    CleanupResources(shared, lifecycle, context);
    return ERROR_NONE;
}
