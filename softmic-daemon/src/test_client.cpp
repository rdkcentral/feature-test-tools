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

#include <libwebsockets.h>

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#ifndef PROJECT_VERSION
#define PROJECT_VERSION "0.0.1"
#endif

namespace {

volatile std::sig_atomic_t g_running = 1;

struct ClientState {
    lws* wsi = nullptr;
    bool connected = false;
    bool sync_req_sent = false;
    bool failed = false;
    uint64_t audio_frames = 0;
    uint64_t audio_bytes = 0;
};

void HandleSignal(int)
{
    g_running = 0;
}

int ClientCallback(lws* wsi, enum lws_callback_reasons reason, void* user, void* in, size_t len)
{
    const auto* proto = lws_get_protocol(wsi);
    auto* state = proto != nullptr ? static_cast<ClientState*>(proto->user) : nullptr;
    if (state == nullptr) {
        return 0;
    }

    switch (reason) {
        case LWS_CALLBACK_CLIENT_ESTABLISHED: {
            state->connected = true;
            state->sync_req_sent = false;
            lws_callback_on_writable(wsi);
            break;
        }
        case LWS_CALLBACK_CLIENT_WRITEABLE: {
            if (!state->sync_req_sent) {
                static constexpr std::string_view kSyncReq = R"({"type":"SYNC_REQ","version":1})";
                std::vector<unsigned char> buf(LWS_PRE + kSyncReq.size());
                std::memcpy(buf.data() + LWS_PRE, kSyncReq.data(), kSyncReq.size());
                const int written = lws_write(wsi, buf.data() + LWS_PRE, kSyncReq.size(), LWS_WRITE_TEXT);
                if (written < static_cast<int>(kSyncReq.size())) {
                    std::cerr << "Failed to send SYNC_REQ\n";
                    state->failed = true;
                    g_running = 0;
                    return -1;
                }
                state->sync_req_sent = true;
                std::cout << "Connected; sent SYNC_REQ" << std::endl;
            }
            break;
        }
        case LWS_CALLBACK_CLIENT_RECEIVE: {
            if (in == nullptr || len == 0) {
                break;
            }
            if (lws_frame_is_binary(wsi) == 0) {
                std::cout << "SYNC/control: " << std::string_view(static_cast<const char*>(in), len) << std::endl;
            } else {
                ++state->audio_frames;
                state->audio_bytes += static_cast<uint64_t>(len);
                std::cout << "Audio frame " << state->audio_frames << ": " << len
                          << " bytes (" << state->audio_bytes << " total)" << std::endl;
            }
            break;
        }
        case LWS_CALLBACK_CLIENT_CONNECTION_ERROR: {
            std::cerr << "Connection error: "
                      << (in != nullptr ? std::string_view(static_cast<const char*>(in), len) : "unknown")
                      << std::endl;
            state->connected = false;
            state->failed = true;
            state->wsi = nullptr;
            g_running = 0;
            break;
        }
        case LWS_CALLBACK_CLIENT_CLOSED: {
            std::cout << "Disconnected" << std::endl;
            if (g_running != 0) {
                state->failed = true;
            }
            state->connected = false;
            state->wsi = nullptr;
            g_running = 0;
            break;
        }
        default:
            break;
    }
    return 0;
}

bool ParsePort(const char* value, int* port)
{
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value || *end != '\0' || parsed <= 0 || parsed > 65535) {
        return false;
    }
    *port = static_cast<int>(parsed);
    return true;
}

}    // namespace

enum ErrorCode {
    ERROR_NONE = 0,
    ERROR_USAGE = 2,
    ERROR_CONTEXT = 3,
    ERROR_CONNECTION = 4
};

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    std::cout << "softmic-test-app v" << PROJECT_VERSION << std::endl;
    if (argc < 3 || argc > 4) {
        std::cerr << "Usage: softmic-test-app <host> <port> [path]\n";
        return ERROR_USAGE;
    }

    int port = 0;
    if (!ParsePort(argv[2], &port)) {
        std::cerr << "Invalid port: " << argv[2] << '\n';
        return ERROR_USAGE;
    }
    const std::string host = argv[1];
    const std::string path = argc == 4 ? argv[3] : "/mic";
    if (path.empty() || path[0] != '/') {
        std::cerr << "Path must start with '/'\n";
        return ERROR_USAGE;
    }

    lws_set_log_level(LLL_ERR, nullptr);

    ClientState state;
    const lws_protocols protocols[] = {
        { "softmic-egress", ClientCallback, 0, 16384, 0, &state, 0 },
        { nullptr, nullptr, 0, 0, 0, nullptr, 0 }
    };

    lws_context_creation_info ctx_info {};
    ctx_info.port = CONTEXT_PORT_NO_LISTEN;
    ctx_info.protocols = protocols;

    lws_context* context = lws_create_context(&ctx_info);
    if (context == nullptr) {
        std::cerr << "Failed to create libwebsockets context\n";
        return ERROR_CONTEXT;
    }

    const std::string authority_host = host.find(':') == std::string::npos ? host : "[" + host + "]";
    const std::string host_header = authority_host + ":" + std::to_string(port);
    lws_client_connect_info conn_info {};
    conn_info.context = context;
    conn_info.address = host.c_str();
    conn_info.port = port;
    conn_info.path = path.c_str();
    conn_info.host = host_header.c_str();
    conn_info.origin = host_header.c_str();
    conn_info.protocol = nullptr;
    conn_info.userdata = &state;
    conn_info.ssl_connection = 0;

    state.wsi = lws_client_connect_via_info(&conn_info);
    if (state.wsi == nullptr) {
        std::cerr << "Failed to initiate connection to " << host << ':' << port << path << '\n';
        lws_context_destroy(context);
        return ERROR_CONNECTION;
    }

    std::signal(SIGINT, HandleSignal);
    std::signal(SIGTERM, HandleSignal);

    while (g_running != 0) {
        if (lws_service(context, 0) < 0) {
            if (g_running != 0) {
                std::cerr << "libwebsockets service loop failed\n";
                state.failed = true;
            }
            break;
        }
    }

    lws_context_destroy(context);
    return state.failed ? ERROR_CONNECTION : ERROR_NONE;
}
