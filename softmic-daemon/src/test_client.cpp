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

#include <nopoll.h>
#include <poll.h>

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

#ifndef PROJECT_VERSION
#define PROJECT_VERSION "0.0.1"
#endif

namespace {

volatile std::sig_atomic_t g_running = 1;

struct ClientState {
    bool connected = false;
    uint64_t audio_frames = 0;
    uint64_t audio_bytes = 0;
};

void HandleSignal(int)
{
    g_running = 0;
}

void OnMessage(noPollCtx*, noPollConn*, noPollMsg* message, noPollPtr user_data)
{
    auto* state = static_cast<ClientState*>(user_data);
    const int payload_size = nopoll_msg_get_payload_size(message);
    if (payload_size < 0) {
        return;
    }

    const auto opcode = nopoll_msg_opcode(message);
    if (opcode == NOPOLL_TEXT_FRAME) {
        const char* payload = reinterpret_cast<const char*>(nopoll_msg_get_payload(message));
        std::cout << "SYNC/control: ";
        if (payload != nullptr) {
            std::cout.write(payload, payload_size);
        }
        std::cout << std::endl;
    } else if (opcode == NOPOLL_BINARY_FRAME) {
        ++state->audio_frames;
        state->audio_bytes += static_cast<uint64_t>(payload_size);
        std::cout << "Audio frame " << state->audio_frames << ": " << payload_size
                  << " bytes (" << state->audio_bytes << " total)" << std::endl;
    }
}

bool ParsePort(const char* value, std::string* port)
{
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value || *end != '\0' || parsed <= 0 || parsed > 65535) {
        return false;
    }
    *port = std::to_string(parsed);
    return true;
}

int CloseAndCleanup(noPollCtx* context, noPollConn* connection, bool send_close_frame, int exit_code)
{
    if (connection != nullptr) {
        if (send_close_frame && nopoll_conn_is_ok(connection)) {
            static const char close_reason[] = "test client stopped";
            nopoll_conn_close_ext(connection, 1000, close_reason, sizeof(close_reason) - 1);
        } else {
            nopoll_conn_close(connection);
        }
        // Do NOT call nopoll_conn_unref(connection) here: nopoll_conn_close* already releases the connection ref.
    }
    if (context != nullptr) {
        nopoll_ctx_unref(context);
    }
    nopoll_cleanup_library();
    return exit_code;
}

}    // namespace

typedef enum ErrorCode_t {
    ERROR_NONE = 0,
    ERROR_USAGE = 2,
    ERROR_CONTEXT = 3,
    ERROR_CONNECTION = 4,
    ERROR_SOCKET = 5
} ErrorCode_t;

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    std::cout << "softmic-test-app v" << PROJECT_VERSION << std::endl;
    if (argc < 3 || argc > 4) {
        std::cerr << "Usage: softmic-test-app <host> <port> [path]\n";
        return ERROR_USAGE;
    }

    std::string port;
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

    noPollCtx* context = nopoll_ctx_new();
    if (context == nullptr) {
        std::cerr << "Failed to create WebSocket context\n";
        return CloseAndCleanup(nullptr, nullptr, false, ERROR_CONTEXT);
    }

    ClientState state;
    nopoll_ctx_set_on_msg(context, OnMessage, &state);

    const bool is_ipv6 = host.find(':') != std::string::npos;
    const std::string origin = is_ipv6
        ? ("http://[" + host + "]:" + port)
        : ("http://" + host + ":" + port);

    // Blocking connect completes TCP + WebSocket Upgrade handshake synchronously in noPoll 0.4.6
    noPollConn* connection = is_ipv6
        ? nopoll_conn_new_opts6(context, nullptr, host.c_str(), port.c_str(), nullptr, path.c_str(), nullptr, origin.c_str())
        : nopoll_conn_new_opts(context, nullptr, host.c_str(), port.c_str(), nullptr, path.c_str(), nullptr, origin.c_str());

    if (connection == nullptr || !nopoll_conn_is_ok(connection)) {
        std::cerr << "Failed to connect to " << host << ':' << port << path << '\n';
        return CloseAndCleanup(context, connection, false, ERROR_CONNECTION);
    }

    if (!nopoll_conn_set_sock_block(nopoll_conn_socket(connection), nopoll_false)) {
        std::cerr << "Failed to configure nonblocking WebSocket socket\n";
        return CloseAndCleanup(context, connection, false, ERROR_SOCKET);
    }

    nopoll_conn_set_on_close(connection, [](noPollCtx*, noPollConn*, noPollPtr data) {
        auto* client = static_cast<ClientState*>(data);
        client->connected = false;
        std::cout << "Disconnected" << std::endl;
        g_running = 0;
    }, &state);

    static const char sync_request[] = "{\"type\":\"SYNC_REQ\",\"version\":1}";
    const int sent = nopoll_conn_send_text(connection, sync_request, sizeof(sync_request) - 1);
    if (sent != static_cast<int>(sizeof(sync_request) - 1)) {
        std::cerr << "Failed to send SYNC_REQ\n";
        return CloseAndCleanup(context, connection, false, ERROR_CONNECTION);
    }
    state.connected = true;
    std::cout << "Connected; sent SYNC_REQ" << std::endl;

    std::signal(SIGINT, HandleSignal);
    std::signal(SIGTERM, HandleSignal);

    while (g_running != 0 && nopoll_conn_is_ok(connection)) {
        struct pollfd pfd {};
        pfd.fd = nopoll_conn_socket(connection);
        pfd.events = POLLIN;
        const int ready = ::poll(&pfd, 1, 50);
        if (ready > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            noPollMsg* msg = nullptr;
            while ((msg = nopoll_conn_get_msg(connection)) != nullptr) {
                OnMessage(context, connection, msg, &state);
                nopoll_msg_unref(msg);
            }
        }
    }

    return CloseAndCleanup(context, connection, state.connected, ERROR_NONE);
}
