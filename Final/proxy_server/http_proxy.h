#ifndef HTTP_PROXY_H
#define HTTP_PROXY_H

#include <stdbool.h>

/// @brief Turns on GET /proxy-status (off by default). It shows memory
/// addresses, so enable it only when just this machine can connect. Call
/// before any worker starts.
extern void http_proxy_enable_status_page(bool enabled);

/// @brief Handles one client connection on a worker thread, then closes it.
/// @param arg heap-allocated int holding the non-blocking client socket;
/// freed here
extern void handle_client_request_thread(void* arg);

/// @brief Answers 503 and closes the socket, without ever blocking. For the
/// accept loop, when the queue is full.
extern void http_proxy_reject_overloaded(int client_socket);

#endif
