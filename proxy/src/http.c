#include "http.h"
#include "network.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#define RESPONSE_BUFFER_SIZE 32768

#define OUTGOING_REQUEST_SIZE 16384
#define HTTP_BAD_GATEWAY 502
#define HTTP_BAD_GATEWAY_REASON "Bad Gateway"

void send_http_error(
    int client_fd,
    int status,
    const char *reason
)
{
    char body[256];

    int body_length = snprintf(
        body, sizeof(body), "%d %s\n", status, reason
    );

    if (body_length < 0 || (size_t)body_length >= sizeof(body)) {
        return;
    }

    char response[1024];

    int response_length = snprintf(
        response, sizeof(response),
        "HTTP/1.0 %d %s\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        status, reason, body_length, body
    );

    if (response_length < 0
        || (size_t)response_length >= sizeof(response)) {
        return;
    }

    send_all(client_fd, response, (size_t)response_length);
}

void forward_get(
    int client_fd,
    const struct destination *destination
)
{
    char *request = malloc(OUTGOING_REQUEST_SIZE);

    if (request == NULL) {
        perror("malloc");
        return;
    }

    int request_length = snprintf(
        request, OUTGOING_REQUEST_SIZE,
        "GET %s HTTP/1.0\r\n"
        "Host: %s:%s\r\n"
        "Connection: close\r\n"
        "\r\n",
        destination->path,
        destination->host,
        destination->port
    );

    if (request_length < 0
        || (size_t)request_length >= OUTGOING_REQUEST_SIZE) {
        fprintf(stderr, "Outgoing request is too large\n");
        free(request);
        return;
    }

    int remote_fd = connect_to_server(destination);

    if (remote_fd == -1) {
        send_http_error(client_fd, HTTP_BAD_GATEWAY, HTTP_BAD_GATEWAY_REASON);
        free(request);
        return;
    }

    if (set_socket_timeouts(remote_fd, 120) == -1) {
        send_http_error(client_fd, HTTP_BAD_GATEWAY, HTTP_BAD_GATEWAY_REASON);
        close(remote_fd);
        free(request);
        return;
    }

    if (send_all(remote_fd, request, (size_t)request_length) == -1) {
        send_http_error(client_fd, HTTP_BAD_GATEWAY, HTTP_BAD_GATEWAY_REASON);
        close(remote_fd);
        free(request);
        return;
    }

    free(request);

    char *buffer = malloc(RESPONSE_BUFFER_SIZE);

    if (buffer == NULL) {
        perror("malloc");
        send_http_error(
            client_fd,
            HTTP_BAD_GATEWAY,
            HTTP_BAD_GATEWAY_REASON
        );
        close(remote_fd);
        return;
    }

    size_t buffer_length = 0;
    size_t header_length = 0;
    size_t content_length = 0;
    size_t body_received = 0;

    int has_content_length = 0;
    int response_started = 0;

    for (;;) {
        if (response_started
            && has_content_length
            && body_received == content_length) {
            break;
        }

        if (buffer_length == RESPONSE_BUFFER_SIZE) {
            fprintf(stderr, "Response headers are too large\n");

            send_http_error(
                client_fd,
                HTTP_BAD_GATEWAY,
                HTTP_BAD_GATEWAY_REASON
            );

            break;
        }

        size_t available = RESPONSE_BUFFER_SIZE - buffer_length;

        if (response_started && has_content_length) {
            size_t remaining = content_length - body_received;

            if (available > remaining) {
                available = remaining;
            }
        }

        ssize_t received = recv(
            remote_fd,
            buffer + buffer_length,
            available,
            0
        );

        if (received == -1) {
            if (errno == EINTR) {
                continue;
            }

            int timed_out =
                errno == EAGAIN || errno == EWOULDBLOCK;

            if (timed_out) {
                fprintf(stderr, "Destination read timeout\n");
            } else {
                perror("recv from server");
            }

            if (!response_started) {
                if (timed_out) {
                    send_http_error(
                        client_fd,
                        504,
                        "Gateway Timeout"
                    );
                } else {
                    send_http_error(
                        client_fd,
                        HTTP_BAD_GATEWAY,
                        HTTP_BAD_GATEWAY_REASON
                    );
                }
            }

            break;
        }

        if (received == 0) {
            if (!response_started) {
                send_http_error(
                    client_fd,
                    HTTP_BAD_GATEWAY,
                    HTTP_BAD_GATEWAY_REASON
                );
            } else if (has_content_length
                       && body_received < content_length) {
                fprintf(
                    stderr,
                    "Incomplete response body: %zu of %zu bytes\n",
                    body_received,
                    content_length
                );
            }

            break;
        }

        buffer_length += (size_t)received;

        if (!response_started) {
            int result = parse_response_length(
                buffer,
                buffer_length,
                &header_length,
                &content_length,
                &has_content_length
            );

            if (result == -2) {
                continue;
            }

            if (result == -1) {
                send_http_error(
                    client_fd,
                    HTTP_BAD_GATEWAY,
                    HTTP_BAD_GATEWAY_REASON
                );

                break;
            }

            size_t body_length = buffer_length - header_length;

            if (has_content_length
                && body_length > content_length) {
                body_length = content_length;
            }

            response_started = 1;

            if (send_all(
                    client_fd,
                    buffer,
                    header_length + body_length
                ) == -1) {
                break;
            }

            body_received = body_length;
        } else {
            if (send_all(
                    client_fd,
                    buffer,
                    buffer_length
                ) == -1) {
                break;
            }

            if (has_content_length) {
                body_received += buffer_length;
            }
        }

        buffer_length = 0;
    }

    free(buffer);
    close(remote_fd);
}
