#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

namespace portfabric::detail {

#ifdef _WIN32
using socket_handle = SOCKET;
inline constexpr socket_handle invalid_socket = INVALID_SOCKET;
using stop_handle = void*;
#else
using socket_handle = int;
inline constexpr socket_handle invalid_socket = -1;
using stop_handle = void*;
#endif

/// True when a usable socket runtime exists on this platform.
bool net_available();

/// Creates a stop handle used to interrupt a blocking accept without a timeout.
stop_handle net_create_stop_handle();
void net_signal_stop(stop_handle handle);
void net_destroy_stop_handle(stop_handle handle);

/// Binds and listens on the given address and port. Port 0 selects an ephemeral
/// port, which is reported through bound_port.
socket_handle net_listen(const std::string& address, std::uint16_t port, std::string& error,
                         std::uint16_t& bound_port);

/// Waits for a connection or for the stop handle to be signalled. Returns
/// invalid_socket and sets stopped when the stop handle was signalled.
socket_handle net_accept(socket_handle listener, stop_handle stop, bool& stopped,
                         std::string& error);

/// Connects to a listening endpoint using a blocking connect.
socket_handle net_connect(const std::string& address, std::uint16_t port, std::string& error);

/// Returned by net_receive when the caller cancelled the wait.
inline constexpr int net_cancelled = -2;

/// Sends the whole buffer. Returns false on failure, or once `cancel` is raised while the peer
/// takes nothing. A part of the buffer may be gone by then, so the connection has to end.
bool net_send_all(socket_handle socket, std::span<const std::byte> bytes, std::string& error,
                  const std::atomic<bool>* cancel = nullptr);

/// Receives available bytes. Returns the number of bytes read, 0 when the peer closed the
/// connection, net_cancelled once `cancel` is raised and -1 on failure.
int net_receive(socket_handle socket, std::byte* buffer, std::size_t size, std::string& error,
                const std::atomic<bool>* cancel = nullptr);

/// Shuts the connection down in both directions. Safe to call repeatedly.
void net_shutdown(socket_handle socket);

/// Closes the socket. Safe to call repeatedly.
void net_close(socket_handle socket);

/// Waits for the socket to become readable, or for the stop handle to be
/// signalled. Returns 1 when readable, 0 when the stop was signalled and -1 on
/// failure. This is what makes shutdown deterministic on Windows, where a
/// blocked recv is not reliably woken by shutdown() alone.
int net_wait_readable(socket_handle socket, stop_handle stop, std::string& error);

}  // namespace portfabric::detail
